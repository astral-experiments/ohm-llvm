//===- OhmLeafObject.cpp - Reuse objects across enum edits ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Adding an enum variant can renumber functions that return discriminants.
// Before optimization, select isolated literals, opaque transfers and
// bounded bitset projections. After optimization, recognize additional
// machine projections. Apply the selected ranges to the live module and
// compare the complete input at the corresponding pipeline stage.
// Require each changed return to occupy its own mov/ret section, with no
// aliases or incoming code/data relocations.
//
//===----------------------------------------------------------------------===//

#include "OhmLeafObject.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/Bitcode/OhmDebugObjectSignature.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/OhmOptimizerState.h"
#include "llvm/Object/ELF.h"
#include "llvm/Support/BLAKE3.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/MathExtras.h"

using namespace llvm;

namespace {

using Digest = std::array<uint8_t, 32>;

StringRef bytes(const Digest &D) {
  return {reinterpret_cast<const char *>(D.data()), D.size()};
}

Digest digest(StringRef S) {
  return BLAKE3::hash<32>(arrayRefFromStringRef(S));
}

Digest binding(StringRef Proof, StringRef Object) {
  BLAKE3 Hash;
  Hash.update("ohm-enum-object-v1");
  Hash.update(digest(Proof));
  Hash.update(Object);
  return Hash.final();
}

// Keep narrow ranges and signed/wrapping ranges intact. Rounding from
// [0, 974) to [0, 976) lets consecutive enum additions share a bound.
bool isLargeTag(const APInt &Lower, const APInt &Upper) {
  return Upper.getBitWidth() == 16 && Lower.isZero() && Upper.ugt(256) &&
         Upper.isNonNegative();
}

Attribute tagRange(const Function &F) {
  if (!F.getReturnType()->isIntegerTy(16) || !F.getName().starts_with("_R"))
    return {};
  auto Attr = F.getAttributes().getRetAttrs().getAttribute(Attribute::Range);
  if (!Attr.isValid())
    return {};
  const ConstantRange &R = Attr.getValueAsConstantRange();
  return isLargeTag(R.getLower(), R.getUpper()) ? Attr : Attribute();
}

struct Leaf {
  ReturnInst *Ret;
  ConstantInt *Value;
};

// The literal cannot flow through a call or address in the IR. Reject
// special entry points and metadata (e.g. type IDs for devirtualization).
std::optional<Leaf> isolatedLeaf(Function &F, const ConstantRange &Range) {
  if (F.getName().contains(char(0)) || !F.hasExternalLinkage() ||
      !F.hasDefaultVisibility() ||
      F.getDLLStorageClass() != GlobalValue::DefaultStorageClass ||
      F.getCallingConv() != CallingConv::C || !F.arg_empty() || F.isVarArg() ||
      !F.use_empty() || F.isUsedByMetadata() || F.hasComdat() ||
      F.hasPersonalityFn() || F.hasPrefixData() || F.hasPrologueData() ||
      F.hasSection() || F.hasGC() || F.hasMetadataOtherThanDebugLocAndGuid() ||
      !hasSingleElement(F))
    return std::nullopt;

  auto &Entry = F.getEntryBlock();
  if (Entry.hasAddressTaken() || !hasSingleElement(Entry))
    return std::nullopt;
  auto *Ret = dyn_cast<ReturnInst>(&Entry.front());
  if (!Ret || Ret->hasMetadataOtherThanDebugLoc())
    return std::nullopt;
  auto *V = dyn_cast_or_null<ConstantInt>(Ret->getReturnValue());
  if (!V || !Range.contains(V->getValue()))
    return std::nullopt;
  return Leaf{Ret, V};
}

// The IR pipeline has finished. Allow a declaration's return range to
// change only on a direct transfer to another opaque Rust call with the
// same parameter range. In particular a comparison, switch, memory
// address or returned parameter cannot observe the precise upper bound.
bool isOpaqueCall(const CallBase &Call) {
  auto *F = Call.getCalledFunction();
  return F && F->isDeclaration() && F->getName().starts_with("_R") &&
         !F->isVarArg() && !Call.hasOperandBundles() &&
         !Call.getReturnedArgOperand() && !Call.onlyReadsMemory() &&
         !Call.hasFnAttr(Attribute::AllocSize) &&
         !Call.hasFnAttr(Attribute::AllocKind);
}

bool hasOnlyTagAttributes(AttributeSet Attrs) {
  for (Attribute A : Attrs)
    if (!A.hasAttribute(Attribute::NoUndef) &&
        !A.hasAttribute(Attribute::Range))
      return false;
  return true;
}

bool transfersTag(const CallBase &Source, Attribute Tag) {
  if (!isOpaqueCall(Source) || !Source.hasOneUse() ||
      Source.isUsedByMetadata() || Source.getMetadata(LLVMContext::MD_range))
    return false;
  const Use &U = *Source.use_begin();
  auto *Sink = dyn_cast<CallBase>(U.getUser());
  if (!Sink || !isOpaqueCall(*Sink) || !Sink->isArgOperand(&U))
    return false;
  unsigned Arg = Sink->getArgOperandNo(&U);
  auto Result = Source.getCalledFunction()->getAttributes().getRetAttrs();
  auto Param = Sink->getCalledFunction()->getAttributes().getParamAttrs(Arg);
  auto CallResult = Source.getAttributes().getRetAttrs();
  auto CallArg = Sink->getAttributes().getParamAttrs(Arg);
  return Result.getAttribute(Attribute::Range) == Tag &&
         Param.getAttribute(Attribute::Range) == Tag &&
         !CallResult.hasAttribute(Attribute::Range) &&
         !CallArg.hasAttribute(Attribute::Range) &&
         hasOnlyTagAttributes(Result) && hasOnlyTagAttributes(Param) &&
         hasOnlyTagAttributes(CallResult) && hasOnlyTagAttributes(CallArg);
}

bool canProjectReturn(Function &F, Attribute Tag) {
  if (!F.isDeclaration())
    return isolatedLeaf(F, Tag.getValueAsConstantRange()).has_value();
  if (F.isUsedByMetadata())
    return false;
  for (const Use &U : F.uses()) {
    auto *Call = dyn_cast<CallBase>(U.getUser());
    if (!Call || !Call->isCallee(&U) || !transfersTag(*Call, Tag))
      return false;
  }
  return true;
}

bool canProjectArgument(Argument &A, Attribute Tag) {
  Function &F = *A.getParent();
  if (!F.isDeclaration() || F.isUsedByMetadata())
    return false;
  for (const Use &U : F.uses()) {
    auto *Sink = dyn_cast<CallBase>(U.getUser());
    if (!Sink || !Sink->isCallee(&U) || Sink->getCalledFunction() != &F)
      return false;
    auto *Source = dyn_cast<CallBase>(Sink->getArgOperand(A.getArgNo()));
    if (!Source || !transfersTag(*Source, Tag))
      return false;
  }
  return true;
}

// MemSDNode::refineRanges drops differing metadata when merging loads.
// Preserve pointer equality relationships with other ranges, including
// ranges DAGCombiner can synthesize when narrowing a wider load to i16.
bool canProjectLoadsIn(const Function &F, uint16_t Upper, uint16_t Rounded) {
  bool Found = false;
  for (const auto &BB : F)
    for (const auto &I : BB) {
      const MDNode *MD = I.getMetadata(LLVMContext::MD_range);
      if (!MD)
        continue;
      auto R = getConstantRangeFromMetadata(*MD);
      if (R.getBitWidth() < 16)
        continue;
      if (R.getBitWidth() > 16)
        R = R.truncate(16);
      if (R.getLower().isZero() &&
          (R.getUpper() == Upper || R.getUpper() == Rounded)) {
        if (Found || !isa<MDTuple>(MD) || MD->isDistinct())
          return false;
        Found = true;
      }
    }
  return Found;
}

// SelectionDAG uses an i16 load's range to compute known bits and sign
// bits. Keep its active width. Also constrain every IR use, since alias
// analysis can still query a GEP index during machine scheduling.
// A low-bit mask must already admit every masked value, and a logical
// right shift must produce the same interval. BasicAA stops its linear
// decomposition at both operations.
bool canProjectLoad(Instruction &I, uint16_t Upper, uint16_t Rounded) {
  auto *L = dyn_cast<LoadInst>(&I);
  if (!L || !L->isSimple() || !L->getType()->isIntegerTy(16) || Upper <= 256 ||
      Rounded < Upper || Rounded > 32768 ||
      Log2_32(Upper - 1) != Log2_32(Rounded - 1))
    return false;
  SmallVector<Value *, 4> Pending{L};
  while (!Pending.empty()) {
    auto *V = Pending.pop_back_val();
    if (V->isUsedByMetadata())
      return false;
    for (User *U : V->users()) {
      if (auto *Ext = dyn_cast<ZExtInst>(U)) {
        Pending.push_back(Ext);
        continue;
      }
      auto *Op = dyn_cast<BinaryOperator>(U);
      if (!Op)
        return false;
      auto *RHS = dyn_cast<ConstantInt>(Op->getOperand(1));
      if (!RHS)
        return false;
      const APInt &K = RHS->getValue();
      if (Op->getOpcode() == Instruction::And && K.isMask() && K.ult(Upper))
        continue;
      if (Op->getOpcode() != Instruction::LShr || Op->isExact() || K.uge(16))
        return false;
      unsigned Shift = K.getZExtValue();
      if (((Upper - 1) >> Shift) != ((Rounded - 1) >> Shift))
        return false;
    }
  }
  return canProjectLoadsIn(*I.getFunction(), Upper, Rounded);
}

bool hasTagRange(const MDNode *MD, uint16_t Upper, bool Sentinel = false) {
  if (!MD || !isa<MDTuple>(MD) || MD->isDistinct() || MD->getNumOperands() != 2)
    return false;
  auto *Low = mdconst::dyn_extract<ConstantInt>(MD->getOperand(0));
  auto *High = mdconst::dyn_extract<ConstantInt>(MD->getOperand(1));
  return Low && High && Low->getType() == High->getType() &&
         Low->getBitWidth() == 16 &&
         (Sentinel ? Low->isMinusOne() : Low->isZero()) &&
         High->getZExtValue() == Upper;
}

// Restrict field addresses to constant byte offsets, as used by Rust.
std::optional<uint64_t> byteOffset(const GetElementPtrInst &Field) {
  if (!Field.isInBounds() || !Field.getSourceElementType()->isIntegerTy(8) ||
      Field.getNumIndices() != 1)
    return std::nullopt;
  auto *Index = dyn_cast<ConstantInt>(Field.getOperand(1));
  if (!Index || Index->isNegative() || !Index->getValue().isIntN(31))
    return std::nullopt;
  return Index->getZExtValue();
}

// A call on another field can return the pointer and expose the tag
// through a second offset. Follow single-use pointer forwards until an
// opaque void call. Reject address computations and non-pointer reads
// inside the forwarders themselves.
bool forwardsField(const Value *V, uint64_t Bytes, unsigned &Budget) {
  while (V->hasOneUse()) {
    const Use &U = *V->use_begin();
    auto *Call = dyn_cast<CallBase>(U.getUser());
    if (!Call || !Call->isArgOperand(&U) || Call->hasOperandBundles())
      return false;
    auto *F = Call->getCalledFunction();
    if (!F || F->isIntrinsic())
      return false;
    if (F->isDeclaration())
      return Call->getType()->isVoidTy();
    if (!Call->getType()->isPointerTy())
      return false;
    for (const BasicBlock &BB : *F)
      for (const Instruction &I : BB) {
        if (!Budget-- || isa<GetElementPtrInst, IntToPtrInst>(I))
          return false;
        if (auto *Read = dyn_cast<LoadInst>(&I)) {
          auto *Ptr = dyn_cast<PointerType>(Read->getType());
          if (!Ptr || F->getDataLayout().getTypeStoreSize(Ptr) > Bytes)
            return false;
        } else if (auto *Write = dyn_cast<StoreInst>(&I)) {
          if (!isa<AllocaInst>(Write->getPointerOperand()))
            return false;
        } else if (I.mayReadOrWriteMemory()) {
          auto *C = dyn_cast<CallBase>(&I);
          if (!C || !C->getCalledFunction() ||
              !C->getCalledFunction()->isDeclaration() ||
              isa<AnyMemIntrinsic>(C))
            return false;
        }
      }
    V = Call;
  }
  return false;
}

// A local consumer of a copied aggregate may read the non-empty tag.
// Check its uses of the parameter, including the offset. An unrelated
// tag read elsewhere in the function gives no information about this one.
bool consumesCopy(const Use &U, uint16_t Upper, uint64_t Offset,
                  unsigned &Budget) {
  auto *Call = dyn_cast<CallBase>(U.getUser());
  if (!Call || !Call->isArgOperand(&U) || Call->hasOperandBundles() ||
      !Call->getType()->isVoidTy())
    return false;
  auto *F = Call->getCalledFunction();
  if (!F || (F->isIntrinsic() && !isa<LifetimeIntrinsic>(Call)))
    return false;
  if (F->isDeclaration())
    return true;
  unsigned Arg = Call->getArgOperandNo(&U);
  if (Arg >= F->arg_size() || !F->getArg(Arg)->hasNoAliasAttr())
    return false;
  bool Found = false;
  for (const Use &V : F->getArg(Arg)->uses()) {
    if (!Budget--)
      return false;
    auto *I = V.getUser();
    if (auto *Read = dyn_cast<LoadInst>(I)) {
      auto *Ptr = dyn_cast<PointerType>(Read->getType());
      if (!Ptr || F->getDataLayout().getTypeStoreSize(Ptr) > Offset)
        return false;
      continue;
    }
    if (auto *Opaque = dyn_cast<CallBase>(I)) {
      auto *Target = Opaque->getCalledFunction();
      if (!Opaque->isArgOperand(&V) || !Target || !Target->isDeclaration() ||
          Target->isIntrinsic() || Opaque->getType()->isPointerTy())
        return false;
      continue;
    }
    auto *Field = dyn_cast<GetElementPtrInst>(I);
    if (!Field || !Field->hasOneUse())
      return false;
    auto At = byteOffset(*Field);
    if (!At)
      return false;
    auto *User = *Field->user_begin();
    if (*At != Offset) {
      if (*At >= Offset || !forwardsField(Field, Offset - *At, Budget))
        return false;
      continue;
    }
    auto *Load = dyn_cast<LoadInst>(User);
    if (Found || !Load || !Load->getType()->isIntegerTy(16) ||
        !hasTagRange(Load->getMetadata(LLVMContext::MD_range), Upper))
      return false;
    Found = true;
  }
  return Found;
}

// Inlining and CSE can expose another read of the same tag. To limit
// missed folds, look for an isolated field in a local aggregate passed
// to opaque routines or copied to a temporary for a void call.
bool isolatedAggregate(const Use &Except, uint16_t Upper, uint64_t Offset,
                       unsigned &Budget) {
  for (const Use &U : Except.get()->uses()) {
    if (!Budget--)
      return false;
    if (&U == &Except)
      continue;
    auto *Call = dyn_cast<CallBase>(U.getUser());
    if (!Call || !Call->isArgOperand(&U) || Call->hasOperandBundles() ||
        !Call->getType()->isVoidTy())
      return false;
    auto *F = Call->getCalledFunction();
    if (!F || !F->isDeclaration())
      return false;
    if (!F->isIntrinsic() || isa<LifetimeIntrinsic>(Call))
      continue;
    auto *Copy = dyn_cast<MemCpyInst>(Call);
    if (!Copy || Copy->isVolatile() || &Copy->getRawSourceUse() != &U ||
        !isa<AllocaInst>(Copy->getRawDest()))
      return false;
    for (const Use &V : Copy->getRawDest()->uses()) {
      if (!Budget--)
        return false;
      if (V.getUser() != Copy && !consumesCopy(V, Upper, Offset, Budget))
        return false;
    }
  }
  return true;
}

bool isolatedTagField(const GetElementPtrInst &Field, uint16_t Upper) {
  unsigned Budget = 256;
  auto Offset = byteOffset(Field);
  const Use &Pointer = Field.getOperandUse(Field.getPointerOperandIndex());
  if (!Offset || !isolatedAggregate(Pointer, Upper, *Offset, Budget))
    return false;
  auto *Base = Field.getPointerOperand();
  if (isa<AllocaInst>(Base))
    return true;
  auto *Arg = dyn_cast<Argument>(Base);
  if (!Arg || !Arg->hasNoAliasAttr())
    return false;
  // If the reader can be inlined, check every actual argument as well.
  for (const Use &U : Arg->getParent()->uses()) {
    auto *Caller = dyn_cast<CallBase>(U.getUser());
    if (!Caller || !Caller->isCallee(&U) || Caller->hasOperandBundles() ||
        Caller->getCalledFunction() != Arg->getParent() ||
        Arg->getArgNo() >= Caller->arg_size())
      return false;
    const Use &Actual = Caller->getArgOperandUse(Arg->getArgNo());
    if (!isa<AllocaInst>(Actual.get()) ||
        !isolatedAggregate(Actual, Upper, *Offset, Budget))
      return false;
  }
  return true;
}

// An optional enum can reserve -1 for None. A direct test of that
// sentinel cannot distinguish the additional nonnegative values admitted
// by rounding the upper bound. Keep the widened range on a cache miss so
// the optimizer always consumes the same facts as the fingerprint.
bool testsOnlySentinel(Instruction &I, uint16_t Upper) {
  auto *Load = dyn_cast<LoadInst>(&I);
  if (!Load || !Load->isSimple() || !Load->getType()->isIntegerTy(16) ||
      !Load->getMetadata(LLVMContext::MD_noundef) || !Load->hasOneUse() ||
      Load->isUsedByMetadata())
    return false;
  auto *Field = dyn_cast<GetElementPtrInst>(Load->getPointerOperand());
  if (!Field || !Field->hasOneUse() || !isolatedTagField(*Field, Upper))
    return false;
  auto *Test = dyn_cast<ICmpInst>(*Load->user_begin());
  if (!Test || !Test->isEquality())
    return false;
  auto *Value = dyn_cast<ConstantInt>(Test->getOperand(1));
  return Value && Value->isMinusOne();
}

// Before inlining, a bitset lookup can pass the tag through local calls.
// Follow only unique, direct transfers. No alias, second caller, operand
// bundle or other use of the argument may observe the precise range.
bool canProjectEarlyLoad(Instruction &I, Attribute Tag, unsigned Upper,
                         unsigned Rounded,
                         SmallVectorImpl<Argument *> &Checked) {
  auto *L = dyn_cast<LoadInst>(&I);
  if (!L || !L->isSimple() || !L->getType()->isIntegerTy(16) ||
      !L->getMetadata(LLVMContext::MD_noundef) ||
      !canProjectLoadsIn(*L->getFunction(), Upper, Rounded))
    return false;

  Value *V = L;
  for (unsigned Hop = 0; Hop < 2 && V->hasOneUse(); ++Hop) {
    const Use &U = *V->use_begin();
    auto *Call = dyn_cast<CallBase>(U.getUser());
    if (V->isUsedByMetadata() || !isa_and_nonnull<CallInst, InvokeInst>(Call) ||
        !Call->isArgOperand(&U) || Call->hasOperandBundles() ||
        Call->getReturnedArgOperand() ||
        Call->getCallingConv() != CallingConv::C)
      return false;
    auto *F = Call->getCalledFunction();
    if (!F || !F->hasLocalLinkage() || F->isDeclaration() || F->isVarArg() ||
        !F->hasOneUse() || F->isUsedByMetadata() ||
        F->getCallingConv() != CallingConv::C)
      return false;
    unsigned N = Call->getArgOperandNo(&U);
    auto Param = F->getAttributes().getParamAttrs(N);
    auto Arg = Call->getAttributes().getParamAttrs(N);
    if (!hasOnlyTagAttributes(Param) || !hasOnlyTagAttributes(Arg) ||
        Param.getAttribute(Attribute::Range) != Tag ||
        Arg.hasAttribute(Attribute::Range))
      return false;
    Checked.push_back(F->getArg(N));
    V = F->getArg(N);
  }

  // The terminal uses partition the tag into a word index and a bit
  // position. Retain the full remainder interval and the largest possible
  // quotient. The actual optimizer sees the widened bound on cache misses
  // as well: marginal intervals alone do not prove optimizer equivalence.
  if (V->isUsedByMetadata() || !V->hasNUses(2))
    return false;
  uint64_t Divisor = 0, Modulus = 0;
  for (User *U : V->users()) {
    if (auto *Ext = dyn_cast<ZExtInst>(U)) {
      if (!Ext->getType()->isIntegerTy(64) || !Ext->hasOneUse() ||
          Ext->isUsedByMetadata())
        return false;
      auto *Op = dyn_cast<BinaryOperator>(*Ext->user_begin());
      if (!Op || Op->getOpcode() != Instruction::UDiv || Op->isExact() ||
          Op->getOperand(0) != Ext)
        return false;
      auto *K = dyn_cast<ConstantInt>(Op->getOperand(1));
      if (!K)
        return false;
      Divisor = K->getZExtValue();
    } else {
      auto *Op = dyn_cast<BinaryOperator>(U);
      if (!Op || Op->getOpcode() != Instruction::URem || Op->getOperand(0) != V)
        return false;
      auto *K = dyn_cast<ConstantInt>(Op->getOperand(1));
      if (!K)
        return false;
      Modulus = K->getZExtValue();
    }
  }
  return Divisor == Modulus && isPowerOf2_64(Divisor) && Divisor <= Upper &&
         (Upper - 1) / Divisor == (Rounded - 1) / Divisor;
}

// Replacing a load range leaves its uniqued tuple in the context. The
// closed-input check must see that tuple and its metadata users. Root the
// entire group in a fixed order, including on an aligned bound. Keep this
// private metadata on success so later line and trait proofs also see the
// complete context. Never overwrite an existing named node.
bool hashEarlyModule(Module &M, unsigned Rounded, bool HasLoads,
                     bool HasSentinels, Digest &Out) {
  constexpr StringLiteral Name = "ohm.leaf.ranges";
  if (M.getNamedMetadata(Name))
    return false;
  NamedMDNode *Ranges = nullptr;
  if (HasLoads || HasSentinels) {
    Ranges = M.getOrInsertNamedMetadata(Name);
    MDBuilder B(M.getContext());
    auto Root = [&](uint16_t Low) {
      for (unsigned N = Rounded - 15; N <= Rounded; ++N) {
        auto *Range = B.createRange(APInt(16, Low), APInt(16, N));
        Ranges->addOperand(Range);
        // rustc may have wrapped the original bound before attaching it to
        // the load. Represent the same wrappers for every bound in the group
        // so the optimizer sees the state encoded in the cache key.
        MetadataAsValue::get(M.getContext(), Range);
      }
    };
    if (HasLoads)
      Root(0);
    if (HasSentinels)
      Root(UINT16_MAX);
  }
  auto Erase = scope_exit([&] {
    if (Ranges)
      M.eraseNamedMetadata(Ranges);
  });
  SmallVector<char, 128> State;
  SmallVector<char, 0> Input;
  if (!ohm::getOptimizerContextState(M, State) ||
      !writeClosedOptimizerInput(M, Input))
    return false;
  BLAKE3 Hash;
  Hash.update(digest(M.getModuleIdentifier()));
  Hash.update(digest(StringRef(State.data(), State.size())));
  Hash.update(StringRef(Input.data(), Input.size()));
  Out = Hash.final();
  Erase.release();
  return true;
}

struct ProjectedFunction {
  Function *F;
  AttributeList Original;
  AttributeList Rounded;
};

struct Change {
  uint16_t Before;
  uint16_t After;
  bool Found = false;
};

using Elf = object::ELF64LE;
using namespace ELF;

bool matchesInstruction(ArrayRef<uint8_t> Code, uint16_t Expected) {
  if (Code.size() == 5 && Code[0] == 0x66 && Code[1] == 0xb8 && Code[4] == 0xc3)
    return support::endian::read16le(Code.data() + 2) == Expected;
  if (Code.size() == 6 && Code[0] == 0xb8 && Code[5] == 0xc3)
    return support::endian::read32le(Code.data() + 1) == Expected;
  return false;
}

bool ordinarySection(uint32_t Type) {
  switch (Type) {
  case SHT_NULL:
  case SHT_PROGBITS:
  case SHT_SYMTAB:
  case SHT_STRTAB:
  case SHT_RELA:
  case SHT_NOBITS:
  case SHT_NOTE:
  case SHT_GROUP:
  case SHT_INIT_ARRAY:
  case SHT_FINI_ARRAY:
  case SHT_PREINIT_ARRAY:
  case SHT_X86_64_UNWIND:
  case SHT_LLVM_ADDRSIG:
    return true;
  default:
    return false;
  }
}

// Cross-section calls and data references require relocations. In
// particular an equivalent function can have become a jump to this leaf.
// Updating it would silently change that other function's return value.
bool isolatedSections(const object::ELF64LEFile &Obj, Elf::ShdrRange Sections,
                      unsigned Symtab, Elf::SymRange Symbols,
                      ArrayRef<Change *> Changes) {
  auto Names = expectedToOptional(Obj.getSectionStringTable(Sections));
  if (!Names)
    return false;
  for (auto &Rel : Sections) {
    if (Rel.sh_type != SHT_RELA)
      continue;
    if (Rel.sh_link != Symtab || !Rel.sh_info ||
        Rel.sh_info >= Sections.size() || Changes[Rel.sh_info])
      return false;
    auto Entries = expectedToOptional(Obj.relas(Rel));
    auto &From = Sections[Rel.sh_info];
    auto Name = expectedToOptional(Obj.getSectionName(From, *Names));
    if (!Entries || !Name)
      return false;
    for (const auto &R : *Entries) {
      uint32_t SI = R.getSymbol(false);
      if (SI >= Symbols.size() || R.r_offset >= From.sh_size)
        return false;
      // Limit allocated relocations to forms with explicit symbol indices.
      // A different symbol can then be ruled out by its section index.
      if ((From.sh_flags & SHF_ALLOC) &&
          !is_contained({R_X86_64_NONE, R_X86_64_64, R_X86_64_PC32,
                         R_X86_64_PLT32, R_X86_64_GOTPCREL, R_X86_64_32,
                         R_X86_64_32S, R_X86_64_TLSGD, R_X86_64_GOTPCRELX,
                         R_X86_64_REX_GOTPCRELX},
                        R.getType(false)))
        return false;
      const auto &S = Symbols[SI];
      if (S.st_shndx >= Sections.size() || !Changes[S.st_shndx])
        continue;
      if (!(From.sh_flags & SHF_ALLOC) && Name->starts_with(".debug_"))
        continue;
      // The length, address and stack effects of the leaf stay fixed.
      if (*Name != ".eh_frame" || From.sh_flags != SHF_ALLOC ||
          (From.sh_type != SHT_PROGBITS && From.sh_type != SHT_X86_64_UNWIND) ||
          R.getType(false) != R_X86_64_PC32 || R.r_addend || S.st_value ||
          From.sh_size - R.r_offset < 4)
        return false;
    }
  }
  return true;
}

bool patchLiterals(std::string &Bytes, StringMap<Change> &Delta) {
  auto Obj = expectedToOptional(object::ELF64LEFile::create(Bytes));
  if (!Obj)
    return false;
  const auto &E = Obj->getHeader();
  if (!E.checkMagic() || E.getFileClass() != ELFCLASS64 ||
      E.getDataEncoding() != ELFDATA2LSB || E.e_version != EV_CURRENT ||
      E.e_machine != EM_X86_64 || E.e_type != ET_REL ||
      E.e_ehsize != sizeof(E) || E.e_phnum || !E.e_shnum ||
      E.e_shnum >= SHN_LORESERVE || !E.e_shstrndx || E.e_shstrndx >= E.e_shnum)
    return false;
  auto Sections = expectedToOptional(Obj->sections());
  if (!Sections || Sections->size() != E.e_shnum ||
      (*Sections)[E.e_shstrndx].sh_type != SHT_STRTAB)
    return false;
  unsigned Symtab = 0;
  for (auto [Index, S] : enumerate(*Sections)) {
    if (!ordinarySection(S.sh_type) || (S.sh_flags & SHF_COMPRESSED) ||
        (S.sh_type != SHT_NOBITS &&
         !expectedToOptional(Obj->getSectionContents(S))))
      return false;
    if (S.sh_type == SHT_SYMTAB) {
      if (Symtab || !Index)
        return false;
      Symtab = Index;
    }
  }
  if (!Symtab)
    return false;
  auto &Table = (*Sections)[Symtab];
  auto Names = expectedToOptional(Obj->getStringTableForSymtab(Table));
  auto Symbols = expectedToOptional(Obj->symbols(&Table));
  if (!Names || !Symbols)
    return false;

  SmallVector<Change *> Changes(Sections->size(), nullptr);
  SmallVector<unsigned> Members(Sections->size(), 0);
  size_t Found = 0;
  for (const auto &S : *Symbols) {
    auto Name = expectedToOptional(S.getName(*Names));
    if (!Name)
      return false;
    auto It = Delta.find(*Name);
    if (S.st_shndx == SHN_UNDEF || S.st_shndx == SHN_ABS ||
        S.st_shndx == SHN_COMMON) {
      if (It != Delta.end())
        return false;
      continue;
    }
    if (S.st_shndx >= Sections->size())
      return false;
    if (S.getType() != STT_SECTION || S.getBinding() != STB_LOCAL ||
        !Name->empty() || S.st_value || S.st_size)
      ++Members[S.st_shndx];
    if (It == Delta.end())
      continue;
    auto &Text = (*Sections)[S.st_shndx];
    if (It->second.Found || S.getType() != STT_FUNC ||
        S.getBinding() != STB_GLOBAL || S.st_other || S.st_value ||
        S.st_size != Text.sh_size || Text.sh_type != SHT_PROGBITS ||
        Text.sh_flags != (SHF_ALLOC | SHF_EXECINSTR) || Text.sh_addr)
      return false;
    ++Found;
    Changes[S.st_shndx] = &It->second;
    It->second.Found = true;
  }
  if (Found != Delta.size() ||
      !isolatedSections(*Obj, *Sections, Symtab, *Symbols, Changes))
    return false;
  for (auto [Index, S] : enumerate(*Sections)) {
    const auto *C = Changes[Index];
    if (!C)
      continue;
    auto Code = expectedToOptional(Obj->getSectionContents(S));
    if (!C->Before || !C->After || Members[Index] != 1 || !Code ||
        !matchesInstruction(*Code, C->Before))
      return false;
    uint64_t Start = S.sh_offset, End = Start + S.sh_size;
    if (Start < sizeof(E) ||
        (Start < E.e_shoff + Sections->size() * sizeof(S) && E.e_shoff < End))
      return false;
    for (const auto &Other : *Sections)
      if (&Other != &S && Other.sh_size && Other.sh_type != SHT_NOBITS &&
          Other.sh_offset < End && Start < Other.sh_offset + Other.sh_size)
        return false;
    size_t Offset = Start + (Code->size() == 5 ? 2 : 1);
    support::endian::write16le(Bytes.data() + Offset, C->After);
  }
  return true;
}
} // namespace

static bool needsStackProtection(const Function &F) {
  return F.hasFnAttribute(Attribute::SafeStack) ||
         F.hasFnAttribute(Attribute::StackProtect) ||
         F.hasFnAttribute(Attribute::StackProtectReq) ||
         F.hasFnAttribute(Attribute::StackProtectStrong);
}

bool ohm_leaf::candidate(const Module &M) {
  const Triple &T = M.getTargetTriple();
  return T.getArch() == Triple::x86_64 && T.isOSBinFormatELF() &&
         M.isMaterialized() && M.getModuleInlineAsm().empty() &&
         M.ifunc_empty() &&
         any_of(M, [](const Function &F) { return tagRange(F).isValid(); }) &&
         none_of(M, needsStackProtection);
}

static std::string prepareLeaf(Module &M, StringRef Configuration, bool Early) {
  if (Configuration.empty() || !ohm_leaf::candidate(M) ||
      (Early && (M.size() > 4096 || M.getInstructionCount() > 100000)))
    return {};
  Attribute Tag;
  SmallVector<Leaf> Leaves;
  for (auto &F : M) {
    auto Range = tagRange(F);
    if (!Range.isValid())
      continue;
    if (Tag.isValid() && Tag != Range)
      return {};
    Tag = Range;
    if (!Early) {
      if (auto Slot = isolatedLeaf(F, Tag.getValueAsConstantRange()))
        Leaves.push_back(*Slot);
    }
  }

  const auto &Range = Tag.getValueAsConstantRange();
  uint16_t Upper = Range.getUpper().getZExtValue();
  APInt Rounded(16, alignTo(Upper, 16));

  // Check the uses of the original declarations before adjusting them.
  // One declaration can supply the argument to another in the same group.
  auto &C = M.getContext();
  SmallVector<ProjectedFunction> Functions;
  SmallVector<std::pair<Instruction *, MDNode *>> Loads;
  SmallVector<std::pair<Instruction *, MDNode *>> Sentinels;
  if (Early && (Rounded.isNegative() ||
                Log2_32(Upper - 1) != Log2_32(Rounded.getZExtValue() - 1)))
    return {};
  if (Early || Rounded != Range.getUpper()) {
    SmallVector<Argument *, 8> Pending, Checked;
    auto To = Attribute::get(C, Attribute::Range,
                             ConstantRange(Range.getLower(), Rounded));
    for (auto &F : M) {
      AttributeList Attrs = F.getAttributes();
      auto Ret = Attrs.getRetAttr(Attribute::Range);
      if (Early && !F.isDeclaration() && (Ret == Tag || Ret == To)) {
        // Collect every definition with the projected return range. LLVM
        // can merge a Rust function with an unmangled export, even if the
        // export already had the wider range.
        auto Slot = isolatedLeaf(F, Ret.getValueAsConstantRange());
        // Masking the last IR reference must not hide a context observer
        // of the original integer from the optimizer input check.
        if (!Slot || Slot->Value->isUsedByMetadata())
          return {};
        Leaves.push_back(*Slot);
      } else if (Ret == Tag && !canProjectReturn(F, Tag)) {
        return {};
      }
      if (Ret == Tag)
        Attrs = Attrs.removeRetAttribute(C, Attribute::Range)
                    .addRetAttribute(C, To);
      for (auto &Arg : F.args()) {
        unsigned N = Arg.getArgNo();
        if (Attrs.getParamAttr(N, Attribute::Range) != Tag)
          continue;
        if (Early && !F.isDeclaration()) {
          if (Pending.size() == 8)
            return {};
          Pending.push_back(&Arg);
        } else if (!canProjectArgument(Arg, Tag))
          return {};
        Attrs = Attrs.removeParamAttribute(C, N, Attribute::Range)
                    .addParamAttribute(C, N, To);
      }
      if (Attrs != F.getAttributes())
        Functions.push_back({&F, F.getAttributes(), Attrs});
      for (auto &BB : F)
        for (auto &I : BB) {
          if (!I.hasMetadataOtherThanDebugLoc())
            continue;
          auto *MD = I.getMetadata(LLVMContext::MD_range);
          if (Early && hasTagRange(MD, Upper, /*Sentinel=*/true) &&
              testsOnlySentinel(I, Upper)) {
            Sentinels.emplace_back(&I, MD);
            continue;
          }
          if (!hasTagRange(MD, Upper))
            continue;
          if (Early) {
            if (Loads.size() == 4 ||
                !canProjectEarlyLoad(I, Tag, Upper, Rounded.getZExtValue(),
                                     Checked))
              return {};
          } else if (!canProjectLoad(I, Upper, Rounded.getZExtValue()))
            return {};
          Loads.emplace_back(&I, MD);
        }
    }
    for (auto *Arg : Pending)
      if (!is_contained(Checked, Arg))
        return {};
  }

  // The actual compiler pipeline sees the same range bounds as the proof.
  // Integer literals have no use list, so restoring them preserves use order.
  for (const auto &Function : Functions)
    Function.F->setAttributes(Function.Rounded);
  if (!Loads.empty()) {
    MDNode *MD = MDBuilder(C).createRange(Range.getLower(), Rounded);
    for (const auto &Load : Loads)
      Load.first->setMetadata(LLVMContext::MD_range, MD);
  }
  if (!Sentinels.empty()) {
    MDNode *MD = MDBuilder(C).createRange(APInt::getAllOnes(16), Rounded);
    for (const auto &Load : Sentinels)
      Load.first->setMetadata(LLVMContext::MD_range, MD);
  }
  for (auto &L : Leaves)
    L.Ret->setOperand(0, ConstantInt::get(L.Value->getType(), 0));
  auto Restore = scope_exit([&] {
    for (auto &L : Leaves)
      L.Ret->setOperand(0, L.Value);
  });
  char *IR = nullptr;
  size_t Size = 0;
  Digest Closed;
  bool Valid =
      Early ? hashEarlyModule(M, Rounded.getZExtValue(), !Loads.empty(),
                              !Sentinels.empty(), Closed)
            : ohm_bc_save_v1(reinterpret_cast<LLVMModuleRef>(&M), &IR, &Size);
  if (!Valid) {
    for (const auto &Load : Loads)
      Load.first->setMetadata(LLVMContext::MD_range, Load.second);
    for (const auto &Load : Sentinels)
      Load.first->setMetadata(LLVMContext::MD_range, Load.second);
    for (const auto &Function : Functions)
      Function.F->setAttributes(Function.Original);
    return {};
  }
  BLAKE3 Hash;
  Hash.update(Early ? "ohm-enum-optimizer-v2" : "ohm-enum-isel-v1");
  Hash.update(digest(Configuration));
  if (Early) {
    Hash.update(Closed);
    if (Leaves.size() > 1) {
      // LLVM can merge functions that return the same tag. Preserve which
      // returns are equal without adding distinct constants to the bitcode.
      SmallDenseMap<ConstantInt *, unsigned> Tags;
      for (const auto &L : Leaves) {
        unsigned Index = Tags.try_emplace(L.Value, Tags.size()).first->second;
        char Bytes[2];
        support::endian::write16le(Bytes, Index);
        Hash.update(StringRef(Bytes, sizeof(Bytes)));
      }
    }
  } else {
    Hash.update(digest(M.getModuleIdentifier()));
    Hash.update(StringRef(IR, Size));
    ohm_bc_free_v1(IR);
  }
  std::string Proof = bytes(Hash.final()).str();
  for (auto &L : Leaves) {
    StringRef Name = L.Ret->getFunction()->getName();
    Proof.append(Name.data(), Name.size());
    Proof.push_back(0);
    char Value[2];
    support::endian::write16le(Value, L.Value->getZExtValue());
    Proof.append(Value, 2);
  }
  return Proof;
}

std::string ohm_leaf::prepare(Module &M, StringRef Configuration) {
  return prepareLeaf(M, Configuration, false);
}

std::string ohm_leaf::prepareEarly(Module &M, StringRef Configuration) {
  return prepareLeaf(M, Configuration, true);
}

std::string ohm_leaf::enroll(StringRef Proof, StringRef Object) {
  if (Proof.size() < 32 || Object.empty())
    return {};
  return (bytes(binding(Proof, Object)) + Proof).str();
}

std::string ohm_leaf::tryReuse(StringRef Proof, StringRef Witness,
                               StringRef Prior) {
  if (Proof.size() < 32 || Witness.size() < 64 || Prior.empty())
    return {};
  StringRef Prev = Witness.drop_front(32);
  if (Prev.take_front(32) != Proof.take_front(32) ||
      bytes(binding(Prev, Prior)) != Witness.take_front(32))
    return {};

  Prev = Prev.drop_front(32);
  Proof = Proof.drop_front(32);
  StringMap<Change> Delta;
  while (!Proof.empty()) {
    auto [Name, Value] = Proof.split(char(0));
    if (Name.empty() || Value.size() < 2 ||
        !Prev.consume_front(Proof.take_front(Name.size() + 1)) ||
        Prev.size() < 2)
      return {};
    uint16_t Before = support::endian::read16le(Prev.data());
    uint16_t After = support::endian::read16le(Value.data());
    if (Before != After)
      Delta.try_emplace(Name, Change{Before, After});
    Prev = Prev.drop_front(2);
    Proof = Value.drop_front(2);
  }
  if (!Prev.empty())
    return {};

  std::string Bytes = Prior.str();
  if (!Delta.empty() && !patchLiterals(Bytes, Delta))
    return {};
  return Bytes;
}
