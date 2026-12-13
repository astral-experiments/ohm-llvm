//===- ValueEnumerator.cpp - Number values and types for bitcode writer ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the ValueEnumerator class.
//
//===----------------------------------------------------------------------===//

#include "ValueEnumerator.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/Argument.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constant.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/GlobalIFunc.h"
#include "llvm/IR/GlobalObject.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Type.h"
#include "llvm/IR/Use.h"
#include "llvm/IR/User.h"
#include "llvm/IR/Value.h"
#include "llvm/IR/ValueSymbolTable.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/Compiler.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <cstddef>
#include <iterator>
#include <tuple>

using namespace llvm;

namespace {

struct OrderMap {
  DenseMap<const Value *, std::pair<unsigned, bool>> IDs;
  unsigned LastGlobalValueID = 0;

  // Only the machine use manifest records absolute IDs. Shuffle predictions
  // depend on relative order and can omit ConstantData (which has no users
  // or operands to visit).
  bool NeedAbsoluteIDs = false;
  OrderMap() = default;

  bool isGlobalValue(unsigned ID) const {
    return ID <= LastGlobalValueID;
  }

  unsigned size() const { return IDs.size(); }
  std::pair<unsigned, bool> &operator[](const Value *V) { return IDs[V]; }

  std::pair<unsigned, bool> lookup(const Value *V) const {
    return IDs.lookup(V);
  }

  void index(const Value *V) {
    // Explicitly sequence get-size and insert-value operations to avoid UB.
    unsigned ID = IDs.size() + 1;
    IDs[V].first = ID;
  }
};

} // end anonymous namespace

static void orderValue(const Value *V, OrderMap &OM) {
  if ((!OM.NeedAbsoluteIDs && isa<ConstantData>(V)) || OM.lookup(V).first)
    return;

  if (const Constant *C = dyn_cast<Constant>(V)) {
    if (C->getNumOperands()) {
      for (const Value *Op : C->operands())
        if (!isa<BasicBlock>(Op) && !isa<GlobalValue>(Op))
          orderValue(Op, OM);
      if (auto *CE = dyn_cast<ConstantExpr>(C))
        if (CE->getOpcode() == Instruction::ShuffleVector)
          orderValue(CE->getShuffleMaskForBitcode(), OM);
    }
  }

  // Note: we cannot cache this lookup above, since inserting into the map
  // changes the map's size, and thus affects the other IDs.
  OM.index(V);
}

static OrderMap orderModule(const Module &M, ValueEnumerationHints Hints,
                            MachineUseState *Uses) {
  // This needs to match the order used by ValueEnumerator::ValueEnumerator()
  // and ValueEnumerator::incorporateFunction().
  OrderMap OM;
  OM.IDs.reserve(Hints.InstructionCount);
  OM.NeedAbsoluteIDs = Uses != nullptr;

  // Initializers of GlobalValues are processed in
  // BitcodeReader::ResolveGlobalAndAliasInits().  Match the order there rather
  // than ValueEnumerator, and match the code in predictValueUseListOrderImpl()
  // by giving IDs in reverse order.
  //
  // Since GlobalValues never reference each other directly (just through
  // initializers), their relative IDs only matter for determining order of
  // uses in their initializers.
  for (const GlobalVariable &G : reverse(M.globals()))
    orderValue(&G, OM);
  for (const GlobalAlias &A : reverse(M.aliases()))
    if (!Uses || !Uses->omits(&A))
      orderValue(&A, OM);
  for (const GlobalIFunc &I : reverse(M.ifuncs()))
    orderValue(&I, OM);
  for (const Function &F : reverse(M))
    orderValue(&F, OM);
  OM.LastGlobalValueID = OM.size();

  auto orderConstantValue = [&OM](const Value *V) {
    if (isa<Constant>(V) || isa<InlineAsm>(V))
      orderValue(V, OM);
  };

  for (const Function &F : M) {
    if (F.isDeclaration())
      continue;
    // Here we need to match the union of ValueEnumerator::incorporateFunction()
    // and WriteFunction().  Basic blocks are implicitly declared before
    // anything else (by declaring their size).
    for (const BasicBlock &BB : F)
      OM.index(&BB);

    // Metadata used by instructions is decoded before the actual instructions,
    // so visit any constants used by it beforehand.
    if (Hints.MayHaveMetadataOperands) {
      for (const BasicBlock &BB : F)
        for (const Instruction &I : BB) {
          auto OrderConstantFromMetadata = [&](Metadata *MD) {
            if (const auto *VAM = dyn_cast<ValueAsMetadata>(MD)) {
              orderConstantValue(VAM->getValue());
            } else if (const auto *AL = dyn_cast<DIArgList>(MD)) {
              for (const auto *VAM : AL->getArgs())
                orderConstantValue(VAM->getValue());
            }
          };

          for (DbgVariableRecord &DVR : filterDbgVars(I.getDbgRecordRange())) {
            OrderConstantFromMetadata(DVR.getRawLocation());
            if (DVR.isDbgAssign())
              OrderConstantFromMetadata(DVR.getRawAddress());
          }

          for (const Value *V : I.operands()) {
            if (const auto *MAV = dyn_cast<MetadataAsValue>(V))
              OrderConstantFromMetadata(MAV->getMetadata());
          }
        }
    }

    for (const Argument &A : F.args())
      OM.index(&A);
    for (const BasicBlock &BB : F)
      for (const Instruction &I : BB) {
        for (const Value *Op : I.operands())
          orderConstantValue(Op);
        if (auto *SVI = dyn_cast<ShuffleVectorInst>(&I))
          orderValue(SVI->getShuffleMaskForBitcode(), OM);
        if (auto *SI = dyn_cast<SwitchInst>(&I)) {
          for (const auto &Case : SI->cases())
            orderValue(Case.getCaseValue(), OM);
        }
        OM.index(&I);
      }
  }
  return OM;
}

static void predictValueUseListOrderImpl(const Value *V, const Function *F,
                                         unsigned ID, const OrderMap &OM,
                                         UseListOrderStack &Stack) {
  // The reader prepends uses, except for forward references to non-globals
  // which it resolves together. For ID 4 the order of user IDs would be
  // 7, 6, 5, 1, 2, 3. Compute the sort key once per use before sorting.
  using Entry = std::pair<uint64_t, unsigned>;
  SmallVector<Entry, 16> List;
  uint32_t Pivot = OM.isGlobalValue(ID) ? 0 : ID;
  for (const Use &U : V->uses()) {
    uint32_t UserID = OM.lookup(U.getUser()).first;
    if (!UserID)
      continue;
    uint32_t Operand = U.getOperandNo();
    uint64_t Key;
    if (UserID > Pivot) {
      // Later users come first, with descending user ID and operand index.
      Key = ~((uint64_t(UserID) << 32) | Operand);
    } else {
      // Rank forward references after all later users, in ascending order.
      Key = (uint64_t(UINT32_MAX - Pivot + UserID) << 32) | Operand;
    }
    List.emplace_back(Key, List.size());
  }
  if (llvm::is_sorted(List))
    return;
  llvm::sort(List);

  // Store the shuffle.
  Stack.emplace_back(V, F, List.size());
  assert(List.size() == Stack.back().Shuffle.size() && "Wrong size");
  for (size_t I = 0, E = List.size(); I != E; ++I)
    Stack.back().Shuffle[I] = List[I].second;
}

static void predictValueUseListOrder(const Value *V, const Function *F,
                                     OrderMap &OM, UseListOrderStack &Stack) {
  if (!V->hasUseList())
    return;

  bool MultipleUses = !V->use_empty() && !V->hasOneUse();
  if (!MultipleUses && !isa<Constant>(V))
    return;

  auto &IDPair = OM[V];
  assert(IDPair.first && "Unmapped value");
  if (IDPair.second)
    // Already predicted.
    return;

  // Do the actual prediction.
  IDPair.second = true;
  if (MultipleUses)
    predictValueUseListOrderImpl(V, F, IDPair.first, OM, Stack);

  // Recursive descent into constants.
  if (const Constant *C = dyn_cast<Constant>(V)) {
    if (C->getNumOperands()) { // Visit GlobalValues.
      for (const Value *Op : C->operands())
        if (isa<Constant>(Op)) // Visit GlobalValues.
          predictValueUseListOrder(Op, F, OM, Stack);
      if (auto *CE = dyn_cast<ConstantExpr>(C))
        if (CE->getOpcode() == Instruction::ShuffleVector)
          predictValueUseListOrder(CE->getShuffleMaskForBitcode(), F, OM,
                                   Stack);
    }
  }
}

// rustc can leave an unused slice constant while constructing a module. Its
// only operand with a use list is a numbered address. The other operand is a
// canonical scalar with no metadata observers. The leaf record below captures
// the entire constant and its position in the address's use list.
static bool isOptimizerSliceLeaf(const User &U, const OrderMap &OM) {
  const auto *S = dyn_cast<ConstantStruct>(&U);
  if (!S || S->getNumOperands() != 2 || !S->getType()->isLiteral() ||
      S->getType()->isPacked())
    return false;
  const auto *Pointer = S->getOperand(0);
  const auto *Length = dyn_cast<PoisonValue>(S->getOperand(1));
  if (!Pointer->getType()->isPointerTy() ||
      Pointer->getType()->getPointerAddressSpace() != 0 ||
      !OM.lookup(Pointer).first || !Length ||
      !Length->getType()->isIntegerTy(64) || Length->hasUseList() ||
      Length->isUsedByMetadata())
    return false;
  if (const auto *Storage = dyn_cast<GlobalVariable>(Pointer))
    return Storage->isConstant() && Storage->hasLocalLinkage();
  // Empty slices also use a literal alignment as their address. The complete
  // cast and its integer operand already appear in ordinary module bitcode.
  const auto *Address = dyn_cast<ConstantExpr>(Pointer);
  return Address && Address->getOpcode() == Instruction::IntToPtr &&
         isa<ConstantInt>(Address->getOperand(0)) &&
         Address->getOperand(0)->getType()->isIntegerTy(64);
}

// Most values only have users described by the normal use-list records. For
// an unreferenced literal aggregate, record its complete operand tuple, then
// record its exact position among the ordinary users of every affected value.
// Number leaves on first encounter in (value ID, actual use-list) order.
static bool encodeMachineLeaves(SmallVectorImpl<const Value *> &Affected,
                                const OrderMap &OM, MachineUseState &State) {
  if (Affected.empty())
    return true;
  auto &Words = State.Leaves;
  llvm::sort(Affected, [&](const Value *L, const Value *R) {
    return OM.lookup(L).first < OM.lookup(R).first;
  });

  enum Word {
    KnownUser,
    NewLeaf,
    PreviousLeaf,
    NumberedOperand,
    LiteralInteger,
    UndefInteger,
    PoisonInteger,
    UndefPointer,
    PoisonPointer,
    ArrayLeaf,
    StructLeaf,
    PackedStructLeaf
  };
  DenseMap<const User *, unsigned> LeafIDs;
  auto EncodeOperand = [&](const Value *V) {
    if (unsigned ID = OM.lookup(V).first) {
      Words.append({NumberedOperand, ID});
      return true;
    }
    // An auxiliary operand with a use list would introduce another
    // unnumbered graph. Only self-describing scalar data are supported.
    if (V->hasUseList())
      return false;
    if (const auto *CI = dyn_cast<ConstantInt>(V)) {
      const APInt &N = CI->getValue();
      if (N.getBitWidth() > 256)
        return false;
      Words.append({LiteralInteger, N.getBitWidth()});
      Words.append(N.getRawData(), N.getRawData() + N.getNumWords());
      return true;
    }
    if (!isa<UndefValue>(V))
      return false;
    bool Poison = isa<PoisonValue>(V);
    if (const auto *IT = dyn_cast<IntegerType>(V->getType()))
      Words.append({Poison ? PoisonInteger : UndefInteger, IT->getBitWidth()});
    else if (const auto *PT = dyn_cast<PointerType>(V->getType()))
      Words.append(
          {Poison ? PoisonPointer : UndefPointer, PT->getAddressSpace()});
    else
      return false;
    return true;
  };

  Words.push_back(Affected.size());
  for (const Value *V : Affected) {
    Words.push_back(OM.lookup(V).first);
    size_t Count = Words.size();
    Words.push_back(0);
    for (const Use &Use : V->uses()) {
      if (Words.size() >= 131072)
        return false;
      ++Words[Count];
      const User *U = Use.getUser();
      Words.push_back(Use.getOperandNo());
      if (unsigned ID = OM.lookup(U).first) {
        Words.append({KnownUser, ID});
        continue;
      }
      auto [It, Inserted] = LeafIDs.try_emplace(U, LeafIDs.size());
      if (!Inserted) {
        Words.append({PreviousLeaf, It->second});
        continue;
      }
      if (U->getNumOperands() > 256 || !U->use_empty() || U->isUsedByMetadata())
        return false;
      if (State.OptimizerInput && !isOptimizerSliceLeaf(*U, OM))
        return false;
      if (const auto *Struct = dyn_cast<ConstantStruct>(U)) {
        if (!Struct->getType()->isLiteral())
          return false;
        Words.append({NewLeaf, Struct->getType()->isPacked() ? PackedStructLeaf
                                                             : StructLeaf});
      } else if (isa<ConstantArray>(U))
        Words.append({NewLeaf, ArrayLeaf});
      else
        return false;
      Words.push_back(U->getNumOperands());
      for (const Value *Op : U->operands())
        if (!EncodeOperand(Op))
          return false;
    }
  }
  return true;
}

// The ordinary bitcode writer can omit users that live only in this
// LLVMContext. Machine passes may consult them, for example when AsmPrinter
// chooses a GOT-relative relocation for an initializer with exactly one use.
static bool hasCompleteMachineUses(const Module &M, const OrderMap &OM,
                                   MachineUseState &State) {
  SmallVector<const Value *, 8> Affected;
  unsigned MetadataEdges = 0;
  auto UsesAreEncoded = [&](const Value *V, std::pair<unsigned, bool> Order) {
    if (!V->hasUseList())
      return true;
    // MetadataAsValue instruction operands have no value-order ID. Each
    // (numbered instruction, explicit operand index) nevertheless identifies
    // the actual value uniquely within this module. Use the least such pair
    // as its anchor and capture the complete live list in its actual order.
    if (!Order.second && !V->use_empty() && !V->hasOneUse()) {
      if (!isa<MetadataAsValue>(V) || Order.first ||
          State.MetadataUses.size() >= 4096)
        return false;
      SmallVector<uint64_t, 8> Record(2);
      std::pair<unsigned, unsigned> Anchor{0, 0};
      for (const Use &U : V->uses()) {
        const auto *I = dyn_cast<Instruction>(U.getUser());
        unsigned ID = OM.lookup(U.getUser()).first;
        unsigned Op = U.getOperandNo();
        if (!I || !ID || Op >= I->getNumOperands() ||
            &I->getOperandUse(Op) != &U || ++MetadataEdges > 65536)
          return false;
        auto Edge = std::make_pair(ID, Op);
        if (!Anchor.first || Edge < Anchor)
          Anchor = Edge;
        Record.append({ID, Op});
      }
      Record[0] = Anchor.first;
      Record[1] = Anchor.second;
      State.MetadataUses.push_back(std::move(Record));
      return true;
    }
    bool HasLeaf = false;
    for (const User *U : V->users()) {
      if (!OM.lookup(U).first && !State.omits(U)) {
        if (!Order.first || !isa<ConstantArray, ConstantStruct>(U))
          return false;
        HasLeaf = true;
      }
    }
    if (HasLeaf) {
      if (Affected.size() >= 4096)
        return false;
      Affected.push_back(V);
    }
    return true;
  };

  DenseSet<const Metadata *> MetadataNodes;
  SmallVector<const Metadata *, 32> PendingMetadata;
  DenseSet<const Value *> ExtraValues;
  SmallVector<const Value *, 16> PendingValues;
  auto AddMetadata = [&](const Metadata *MD) {
    if (MD && MetadataNodes.insert(MD).second)
      PendingMetadata.push_back(MD);
  };
  auto AddValue = [&](const Value *V) {
    if (V && !OM.lookup(V).first && ExtraValues.insert(V).second)
      PendingValues.push_back(V);
  };
  auto AddAttachments = [&](const auto &Object) {
    SmallVector<std::pair<unsigned, MDNode *>, 4> Kinds;
    Object.getAllMetadata(Kinds);
    for (const auto &Entry : Kinds)
      AddMetadata(Entry.second);
  };

  // Use the writer's map for globals, function bodies, switch cases and the
  // implicit shuffle mask constants. A metadata-only user is not necessarily
  // part of that map, even though its operands appear somewhere in the file.
  for (const auto &Entry : OM.IDs) {
    const Value *V = Entry.first;
    if (!UsesAreEncoded(V, Entry.second))
      return false;
    if (const auto *BB = dyn_cast<BasicBlock>(V)) {
      // A BlockAddress can mark its block without creating a Use on it.
      if (BB->hasAddressTaken() && !OM.lookup(BlockAddress::lookup(BB)).first)
        return false;
    } else if (const auto *I = dyn_cast<Instruction>(V)) {
      if (I->hasDbgRecords())
        return false;
      if (I->hasMetadata())
        AddAttachments(*I);
      for (const Value *Op : I->operands())
        if (isa<MetadataAsValue>(Op))
          AddValue(Op);
    } else if (const auto *GO = dyn_cast<GlobalObject>(V))
      AddAttachments(*GO);
  }
  for (const Function &F : M)
    if (F.isDeclaration())
      for (const Argument &Arg : F.args())
        AddValue(&Arg);
  for (const NamedMDNode &N : M.named_metadata())
    for (const MDNode *MD : N.operands())
      AddMetadata(MD);

  // Include values reachable only through metadata. If the writer does not
  // predict an order for a value, only an empty or singleton use list has a
  // fully determined order.
  while (!PendingValues.empty() || !PendingMetadata.empty()) {
    while (!PendingValues.empty()) {
      const Value *V = PendingValues.pop_back_val();
      if (!UsesAreEncoded(V, {0, false}))
        return false;
      if (const auto *U = dyn_cast<User>(V))
        for (const Use &Op : U->operands())
          AddValue(Op.get());
      if (const auto *MAV = dyn_cast<MetadataAsValue>(V))
        AddMetadata(MAV->getMetadata());
    }
    while (!PendingMetadata.empty()) {
      const Metadata *MD = PendingMetadata.pop_back_val();
      if (const auto *Args = dyn_cast<DIArgList>(MD))
        for (const ValueAsMetadata *Arg : Args->getArgs())
          AddMetadata(Arg);
      if (const auto *N = dyn_cast<MDNode>(MD))
        for (const MDOperand &Op : N->operands())
          AddMetadata(Op.get());
      if (const auto *VAM = dyn_cast<ValueAsMetadata>(MD))
        AddValue(VAM->getValue());
    }
  }
  llvm::sort(State.MetadataUses);
  return encodeMachineLeaves(Affected, OM, State);
}

static UseListOrderStack predictUseListOrder(const Module &M,
                                             MachineUseState *Uses,
                                             ValueEnumerationHints Hints) {
  OrderMap OM = orderModule(M, Hints, Uses);

  // Use-list orders need to be serialized after all the users have been added
  // to a value, or else the shuffles will be incomplete.  Store them per
  // function in a stack.
  //
  // Aside from function order, the order of values doesn't matter much here.
  UseListOrderStack Stack;

  // We want to visit the functions backward now so we can list function-local
  // constants in the last Function they're used in.  Module-level constants
  // have already been visited above.
  for (const Function &F : llvm::reverse(M)) {
    auto PredictValueOrderFromMetadata = [&](Metadata *MD) {
      if (const auto *VAM = dyn_cast<ValueAsMetadata>(MD)) {
        predictValueUseListOrder(VAM->getValue(), &F, OM, Stack);
      } else if (const auto *AL = dyn_cast<DIArgList>(MD)) {
        for (const auto *VAM : AL->getArgs())
          predictValueUseListOrder(VAM->getValue(), &F, OM, Stack);
      }
    };
    if (F.isDeclaration())
      continue;
    for (const BasicBlock &BB : F)
      predictValueUseListOrder(&BB, &F, OM, Stack);
    for (const Argument &A : F.args())
      predictValueUseListOrder(&A, &F, OM, Stack);
    for (const BasicBlock &BB : F) {
      for (const Instruction &I : BB) {
        for (DbgVariableRecord &DVR : filterDbgVars(I.getDbgRecordRange())) {
          PredictValueOrderFromMetadata(DVR.getRawLocation());
          if (DVR.isDbgAssign())
            PredictValueOrderFromMetadata(DVR.getRawAddress());
        }
        for (const Value *Op : I.operands()) {
          if (isa<Constant>(*Op) || isa<InlineAsm>(*Op)) // Visit GlobalValues.
            predictValueUseListOrder(Op, &F, OM, Stack);
          if (const auto *MAV = dyn_cast<MetadataAsValue>(Op))
            PredictValueOrderFromMetadata(MAV->getMetadata());
        }
        if (auto *SVI = dyn_cast<ShuffleVectorInst>(&I))
          predictValueUseListOrder(SVI->getShuffleMaskForBitcode(), &F, OM,
                                   Stack);
        predictValueUseListOrder(&I, &F, OM, Stack);
      }
    }
  }

  // Visit globals last, since the module-level use-list block will be seen
  // before the function bodies are processed.
  for (const GlobalVariable &G : M.globals())
    predictValueUseListOrder(&G, nullptr, OM, Stack);
  for (const Function &F : M)
    predictValueUseListOrder(&F, nullptr, OM, Stack);
  for (const GlobalAlias &A : M.aliases())
    if (!Uses || !Uses->omits(&A))
      predictValueUseListOrder(&A, nullptr, OM, Stack);
  for (const GlobalIFunc &I : M.ifuncs())
    predictValueUseListOrder(&I, nullptr, OM, Stack);
  for (const GlobalVariable &G : M.globals())
    if (G.hasInitializer())
      predictValueUseListOrder(G.getInitializer(), nullptr, OM, Stack);
  for (const GlobalAlias &A : M.aliases())
    if (!Uses || !Uses->omits(&A))
      predictValueUseListOrder(A.getAliasee(), nullptr, OM, Stack);
  for (const GlobalIFunc &I : M.ifuncs())
    predictValueUseListOrder(I.getResolver(), nullptr, OM, Stack);
  for (const Function &F : M) {
    for (const Use &U : F.operands())
      predictValueUseListOrder(U.get(), nullptr, OM, Stack);
  }

  if (Uses)
    Uses->Complete = hasCompleteMachineUses(M, OM, *Uses);
  return Stack;
}

static bool isIntOrIntVectorValue(const std::pair<const Value*, unsigned> &V) {
  return V.first->getType()->isIntOrIntVectorTy();
}

void ValueEnumerator::getNonDebugAttachments(
    const Instruction &I,
    SmallVectorImpl<std::pair<unsigned, MDNode *>> &MDs) const {
  I.getAllMetadataOtherThanDebugLoc(MDs);
  if (!OmittedAsmLocation || MDs.empty())
    return;
  const auto *Call = dyn_cast<CallBase>(&I);
  if (!Call || !Call->isInlineAsm())
    return;
  llvm::erase_if(MDs, [&](const auto &MD) {
    if (MD.first != OmittedAsmLocation || !isa<MDTuple>(MD.second) ||
        MD.second->getNumOperands() != 1)
      return false;
    auto *Cookie = mdconst::dyn_extract_or_null<ConstantInt>(
        MD.second->getOperand(0));
    return Cookie && Cookie->getBitWidth() == 64;
  });
}

ValueEnumerator::ValueEnumerator(const Module &M,
                                 bool ShouldPreserveUseListOrder,
                                 MachineUseState *Uses,
                                 ValueEnumerationHints Hints)
    : OmittedAsmLocation(Hints.OmittedAsmLocation),
      OmittedAliases(Uses ? Uses->Omit : nullptr),
      ShouldPreserveUseListOrder(ShouldPreserveUseListOrder) {
  if (ShouldPreserveUseListOrder && !Hints.HasClosedUseOrder)
    UseListOrders = predictUseListOrder(M, Uses, Hints);
  MetadataMap.reserve(Hints.InstructionCount / 2);
  ValueMap.reserve(Hints.InstructionCount / 4);

  // Enumerate the global variables.
  for (const GlobalVariable &GV : M.globals()) {
    EnumerateValue(&GV);
    EnumerateType(GV.getValueType());
  }

  // Enumerate the functions.
  for (const Function & F : M) {
    EnumerateValue(&F);
    EnumerateType(F.getFunctionType());
    EnumerateAttributes(F.getAttributes());
  }

  // Enumerate the aliases.
  for (const GlobalAlias &GA : M.aliases()) {
    if (Uses && Uses->omits(&GA))
      continue;
    EnumerateValue(&GA);
    EnumerateType(GA.getValueType());
  }

  // Enumerate the ifuncs.
  for (const GlobalIFunc &GIF : M.ifuncs()) {
    EnumerateValue(&GIF);
    EnumerateType(GIF.getValueType());
  }

  // Remember what is the cutoff between globalvalue's and other constants.
  unsigned FirstConstant = Values.size();

  // Enumerate the global variable initializers and attributes.
  for (const GlobalVariable &GV : M.globals()) {
    if (GV.hasInitializer())
      EnumerateValue(GV.getInitializer());
    if (GV.hasAttributes())
      EnumerateAttributes(GV.getAttributesAsList(AttributeList::FunctionIndex));
  }

  // Enumerate the aliasees.
  for (const GlobalAlias &GA : M.aliases())
    if (!Uses || !Uses->omits(&GA))
      EnumerateValue(GA.getAliasee());

  // Enumerate the ifunc resolvers.
  for (const GlobalIFunc &GIF : M.ifuncs())
    EnumerateValue(GIF.getResolver());

  // Enumerate any optional Function data.
  for (const Function &F : M)
    for (const Use &U : F.operands())
      EnumerateValue(U.get());

  // Enumerate the metadata type.
  //
  // TODO: Move this to ValueEnumerator::EnumerateOperandType() once bitcode
  // only encodes the metadata type when it's used as a value.
  EnumerateType(Type::getMetadataTy(M.getContext()));

  // Insert constants and metadata that are named at module level into the slot
  // pool so that the module symbol table can refer to them...
  EnumerateValueSymbolTable(M.getValueSymbolTable());
  EnumerateNamedMetadata(M);

  SmallVector<std::pair<unsigned, MDNode *>, 8> MDs;
  for (const GlobalVariable &GV : M.globals()) {
    MDs.clear();
    GV.getAllMetadata(MDs);
    for (const auto &I : MDs)
      // FIXME: Pass GV to EnumerateMetadata and arrange for the bitcode writer
      // to write metadata to the global variable's own metadata block
      // (PR28134).
      EnumerateMetadata(nullptr, I.second);
  }

  // Enumerate types used by function bodies and argument lists.
  for (const Function &F : M) {
    for (const Argument &A : F.args())
      EnumerateType(A.getType());

    // Enumerate metadata attached to this function.
    MDs.clear();
    F.getAllMetadata(MDs);
    for (const auto &I : MDs)
      EnumerateMetadata(F.isDeclaration() ? nullptr : &F, I.second);

    const Metadata *LastScope = nullptr;
    const Metadata *LastInlinedAt = nullptr;
    unsigned FunctionID = getMetadataFunctionID(&F);
    for (const BasicBlock &BB : F)
      for (const Instruction &I : BB) {
        // Local metadata is enumerated during function-incorporation, but
        // any ConstantAsMetadata arguments in a DIArgList should be examined
        // now.
        auto EnumerateNonLocalValuesFromMetadata = [&](Metadata *MD) {
          assert(MD && "Metadata unexpectedly null");
          if (const auto *AL = dyn_cast<DIArgList>(MD)) {
            for (const auto *VAM : AL->getArgs()) {
              if (isa<ConstantAsMetadata>(VAM))
                EnumerateMetadata(FunctionID, VAM);
            }
            return;
          }

          if (!isa<LocalAsMetadata>(MD))
            EnumerateMetadata(FunctionID, MD);
        };

        for (DbgRecord &DR : I.getDbgRecordRange()) {
          if (DbgLabelRecord *DLR = dyn_cast<DbgLabelRecord>(&DR)) {
            EnumerateMetadata(FunctionID, DLR->getLabel());
            EnumerateMetadata(FunctionID, &*DLR->getDebugLoc());
            continue;
          }
          // Enumerate non-local location metadata.
          DbgVariableRecord &DVR = cast<DbgVariableRecord>(DR);
          EnumerateNonLocalValuesFromMetadata(DVR.getRawLocation());
          EnumerateMetadata(FunctionID, DVR.getExpression());
          EnumerateMetadata(FunctionID, DVR.getVariable());
          EnumerateMetadata(FunctionID, &*DVR.getDebugLoc());
          if (DVR.isDbgAssign()) {
            EnumerateNonLocalValuesFromMetadata(DVR.getRawAddress());
            EnumerateMetadata(FunctionID, DVR.getAssignID());
            EnumerateMetadata(FunctionID, DVR.getAddressExpression());
          }
        }
        for (const Use &Op : I.operands()) {
          auto *MD = dyn_cast<MetadataAsValue>(&Op);
          if (!MD) {
            EnumerateOperandType(Op);
            continue;
          }

          EnumerateNonLocalValuesFromMetadata(MD->getMetadata());
        }
        if (auto *SVI = dyn_cast<ShuffleVectorInst>(&I))
          EnumerateType(SVI->getShuffleMaskForBitcode()->getType());
        if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
          EnumerateType(GEP->getSourceElementType());
        if (auto *AI = dyn_cast<AllocaInst>(&I))
          EnumerateType(AI->getAllocatedType());
        EnumerateType(I.getType());
        if (const auto *Call = dyn_cast<CallBase>(&I)) {
          EnumerateAttributes(Call->getAttributes());
          EnumerateType(Call->getFunctionType());
        }

        // Enumerate metadata attached with this instruction.
        if (I.hasMetadataOtherThanDebugLoc()) {
          MDs.clear();
          getNonDebugAttachments(I, MDs);
          for (const auto &MD : MDs)
            EnumerateMetadata(FunctionID, MD.second);
        }

        // Don't enumerate the location directly -- it has a special record
        // type -- but enumerate its operands.
        // Adjacent locations often share both operands. Once enumerated in
        // this function, an operand can only keep its tag or become global.
        if (DILocation *L = I.getDebugLoc()) {
          const Metadata *Scope = L->getRawScope();
          const Metadata *InlinedAt = L->getRawInlinedAt();
          if (Scope != LastScope)
            EnumerateMetadata(FunctionID, Scope);
          if (InlinedAt != LastInlinedAt)
            EnumerateMetadata(FunctionID, InlinedAt);
          LastScope = Scope;
          LastInlinedAt = InlinedAt;
        }
      }
  }
  for (const GlobalIFunc &GIF : M.ifuncs()) {
    MDs.clear();
    GIF.getAllMetadata(MDs);
    for (const auto &I : MDs)
      EnumerateMetadata(nullptr, I.second);
  }

  // Optimize constant ordering.
  OptimizeConstants(FirstConstant, Values.size());

  // Organize metadata ordering.
  organizeMetadata();
}

unsigned ValueEnumerator::getComdatID(const Comdat *C) const {
  unsigned ComdatID = Comdats.idFor(C);
  assert(ComdatID && "Comdat not found!");
  return ComdatID;
}

unsigned ValueEnumerator::getAggregateOperandID(const Constant *C,
                                                    unsigned Operand) const {
  const Value *V = C->getOperand(Operand);
  if (SourceMap && Operand == 1 && SourceMap->CallerInitializers.contains(C))
    return getRawValueID(V);
  return getValueID(V);
}

unsigned ValueEnumerator::getValueID(const Value *V) const {
  if (SourceMap && !SourceMap->CallerTails.empty())
    if (auto *Data = dyn_cast<ConstantDataSequential>(V))
      if (SourceMap->CallerTails.contains(Data))
        SourceMap->Valid = false;
  return getRawValueID(V);
}

unsigned ValueEnumerator::getRawValueID(const Value *V) const {
  if (auto *MD = dyn_cast<MetadataAsValue>(V))
    return getMetadataID(MD->getMetadata());

  ValueMapType::const_iterator I = ValueMap.find(V);
  assert(I != ValueMap.end() && "Value not in slotcalculator!");
  return I->second-1;
}

#if !defined(NDEBUG) || defined(LLVM_ENABLE_DUMP)
LLVM_DUMP_METHOD void ValueEnumerator::dump() const {
  print(dbgs(), ValueMap, "Default");
  dbgs() << '\n';
  print(dbgs(), MetadataMap, "MetaData");
  dbgs() << '\n';
}
#endif

void ValueEnumerator::print(raw_ostream &OS, const ValueMapType &Map,
                            const char *Name) const {
  OS << "Map Name: " << Name << "\n";
  OS << "Size: " << Map.size() << "\n";
  for (const auto &I : Map) {
    const Value *V = I.first;
    if (V->hasName())
      OS << "Value: " << V->getName();
    else
      OS << "Value: [null]\n";
    V->print(errs());
    errs() << '\n';

    OS << " Uses(" << V->getNumUses() << "):";
    for (const Use &U : V->uses()) {
      if (&U != &*V->use_begin())
        OS << ",";
      if(U->hasName())
        OS << " " << U->getName();
      else
        OS << " [null]";

    }
    OS <<  "\n\n";
  }
}

void ValueEnumerator::print(raw_ostream &OS, const MetadataMapType &Map,
                            const char *Name) const {
  OS << "Map Name: " << Name << "\n";
  OS << "Size: " << Map.size() << "\n";
  for (const auto &I : Map) {
    const Metadata *MD = I.first;
    OS << "Metadata: slot = " << I.second.ID << "\n";
    OS << "Metadata: function = " << I.second.F << "\n";
    MD->print(OS);
    OS << "\n";
  }
}

/// OptimizeConstants - Reorder constant pool for denser encoding.
void ValueEnumerator::OptimizeConstants(unsigned CstStart, unsigned CstEnd) {
  if (CstStart == CstEnd || CstStart+1 == CstEnd) return;

  if (ShouldPreserveUseListOrder)
    // Optimizing constants makes the use-list order difficult to predict.
    // Disable it for now when trying to preserve the order.
    return;

  std::stable_sort(Values.begin() + CstStart, Values.begin() + CstEnd,
                   [this](const std::pair<const Value *, unsigned> &LHS,
                          const std::pair<const Value *, unsigned> &RHS) {
    // Sort by plane.
    if (LHS.first->getType() != RHS.first->getType())
      return getTypeID(LHS.first->getType()) < getTypeID(RHS.first->getType());
    // Then by frequency.
    return LHS.second > RHS.second;
  });

  // Ensure that integer and vector of integer constants are at the start of the
  // constant pool.  This is important so that GEP structure indices come before
  // gep constant exprs.
  std::stable_partition(Values.begin() + CstStart, Values.begin() + CstEnd,
                        isIntOrIntVectorValue);

  // Rebuild the modified portion of ValueMap.
  for (; CstStart != CstEnd; ++CstStart)
    ValueMap[Values[CstStart].first] = CstStart+1;
}

/// EnumerateValueSymbolTable - Insert all of the values in the specified symbol
/// table into the values table.
void ValueEnumerator::EnumerateValueSymbolTable(const ValueSymbolTable &VST) {
  for (const auto &VI : VST)
    if (!omitsAlias(VI.getValue()))
      EnumerateValue(VI.getValue());
}

/// Insert all of the values referenced by named metadata in the specified
/// module.
void ValueEnumerator::EnumerateNamedMetadata(const Module &M) {
  for (const auto &I : M.named_metadata())
    EnumerateNamedMDNode(&I);
}

void ValueEnumerator::EnumerateNamedMDNode(const NamedMDNode *MD) {
  for (const MDNode *N : MD->operands())
    EnumerateMetadata(nullptr, N);
}

unsigned ValueEnumerator::getMetadataFunctionID(const Function *F) const {
  return F ? getValueID(F) + 1 : 0;
}

void ValueEnumerator::EnumerateMetadata(const Function *F, const Metadata *MD) {
  EnumerateMetadata(getMetadataFunctionID(F), MD);
}

void ValueEnumerator::EnumerateFunctionLocalMetadata(
    const Function &F, const LocalAsMetadata *Local) {
  EnumerateFunctionLocalMetadata(getMetadataFunctionID(&F), Local);
}

void ValueEnumerator::EnumerateFunctionLocalListMetadata(
    const Function &F, const DIArgList *ArgList) {
  EnumerateFunctionLocalListMetadata(getMetadataFunctionID(&F), ArgList);
}

void ValueEnumerator::dropFunctionFromMetadata(
    MetadataMapType::value_type &FirstMD) {
  SmallVector<const MDNode *, 64> Worklist;
  auto push = [&Worklist](MetadataMapType::value_type &MD) {
    auto &Entry = MD.second;

    // Nothing to do if this metadata isn't tagged.
    if (!Entry.F)
      return;

    // Drop the function tag.
    Entry.F = 0;

    // If this is has an ID and is an MDNode, then its operands have entries as
    // well.  We need to drop the function from them too.
    if (Entry.ID)
      if (auto *N = dyn_cast<MDNode>(MD.first))
        Worklist.push_back(N);
  };
  push(FirstMD);
  while (!Worklist.empty())
    for (const Metadata *Op : Worklist.pop_back_val()->operands()) {
      if (!Op)
        continue;
      auto MD = MetadataMap.find(Op);
      if (MD != MetadataMap.end())
        push(*MD);
    }
}

void ValueEnumerator::EnumerateMetadata(unsigned F, const Metadata *MD) {
  // It's vital for reader efficiency that uniqued subgraphs are done in
  // post-order; it's expensive when their operands have forward references.
  // If a distinct node is referenced from a uniqued node, it'll be delayed
  // until the uniqued subgraph has been completely traversed.
  SmallVector<const MDNode *, 32> DelayedDistinctNodes;

  // Start by enumerating MD, and then work through its transitive operands in
  // post-order.  This requires a depth-first search.
  SmallVector<std::pair<const MDNode *, MDNode::op_iterator>, 32> Worklist;
  if (const MDNode *N = enumerateMetadataImpl(F, MD))
    Worklist.push_back(std::make_pair(N, N->op_begin()));

  while (!Worklist.empty()) {
    const MDNode *N = Worklist.back().first;

    // Enumerate operands until we hit a new node.  We need to traverse these
    // nodes' operands before visiting the rest of N's operands.
    MDNode::op_iterator I = std::find_if(
        Worklist.back().second, N->op_end(),
        [&](const Metadata *MD) { return enumerateMetadataImpl(F, MD); });
    if (I != N->op_end()) {
      auto *Op = cast<MDNode>(*I);
      Worklist.back().second = ++I;

      // Delay traversing Op if it's a distinct node and N is uniqued.
      if (Op->isDistinct() && !N->isDistinct())
        DelayedDistinctNodes.push_back(Op);
      else
        Worklist.push_back(std::make_pair(Op, Op->op_begin()));
      continue;
    }

    // All the operands have been visited.  Now assign an ID.
    Worklist.pop_back();
    MDs.push_back(N);
    MetadataMap[N].ID = MDs.size();

    // Flush out any delayed distinct nodes; these are all the distinct nodes
    // that are leaves in last uniqued subgraph.
    if (Worklist.empty() || Worklist.back().first->isDistinct()) {
      for (const MDNode *N : DelayedDistinctNodes)
        Worklist.push_back(std::make_pair(N, N->op_begin()));
      DelayedDistinctNodes.clear();
    }
  }
}

const MDNode *ValueEnumerator::enumerateMetadataImpl(unsigned F, const Metadata *MD) {
  if (!MD)
    return nullptr;

  assert(
      (isa<MDNode>(MD) || isa<MDString>(MD) || isa<ConstantAsMetadata>(MD)) &&
      "Invalid metadata kind");

  auto Insertion = MetadataMap.insert(std::make_pair(MD, MDIndex(F)));
  MDIndex &Entry = Insertion.first->second;
  if (!Insertion.second) {
    // Already mapped.  If F doesn't match the function tag, drop it.
    if (Entry.hasDifferentFunction(F))
      dropFunctionFromMetadata(*Insertion.first);
    return nullptr;
  }

  // Don't assign IDs to metadata nodes.
  if (auto *N = dyn_cast<MDNode>(MD))
    return N;

  // Save the metadata.
  MDs.push_back(MD);
  Entry.ID = MDs.size();

  // Enumerate the constant, if any.
  if (auto *C = dyn_cast<ConstantAsMetadata>(MD))
    EnumerateValue(C->getValue());

  return nullptr;
}

/// EnumerateFunctionLocalMetadata - Incorporate function-local metadata
/// information reachable from the metadata.
void ValueEnumerator::EnumerateFunctionLocalMetadata(
    unsigned F, const LocalAsMetadata *Local) {
  assert(F && "Expected a function");

  // Check to see if it's already in!
  MDIndex &Index = MetadataMap[Local];
  if (Index.ID) {
    assert(Index.F == F && "Expected the same function");
    return;
  }

  MDs.push_back(Local);
  Index.F = F;
  Index.ID = MDs.size();

  EnumerateValue(Local->getValue());
}

/// EnumerateFunctionLocalListMetadata - Incorporate function-local metadata
/// information reachable from the metadata.
void ValueEnumerator::EnumerateFunctionLocalListMetadata(
    unsigned F, const DIArgList *ArgList) {
  assert(F && "Expected a function");

  // Check to see if it's already in!
  MDIndex &Index = MetadataMap[ArgList];
  if (Index.ID) {
    assert(Index.F == F && "Expected the same function");
    return;
  }

  for (ValueAsMetadata *VAM : ArgList->getArgs()) {
    if (isa<LocalAsMetadata>(VAM)) {
      assert(MetadataMap.count(VAM) &&
             "LocalAsMetadata should be enumerated before DIArgList");
      assert(MetadataMap[VAM].F == F &&
             "Expected LocalAsMetadata in the same function");
    } else {
      assert(isa<ConstantAsMetadata>(VAM) &&
             "Expected LocalAsMetadata or ConstantAsMetadata");
      assert(ValueMap.count(VAM->getValue()) &&
             "Constant should be enumerated beforeDIArgList");
      EnumerateMetadata(F, VAM);
    }
  }

  MDs.push_back(ArgList);
  Index.F = F;
  Index.ID = MDs.size();
}

static unsigned getMetadataTypeOrder(const Metadata *MD) {
  // Strings are emitted in bulk and must come first.
  if (isa<MDString>(MD))
    return 0;

  // ConstantAsMetadata doesn't reference anything.  We may as well shuffle it
  // to the front since we can detect it.
  auto *N = dyn_cast<MDNode>(MD);
  if (!N)
    return 1;

  // The reader is fast forward references for distinct node operands, but slow
  // when uniqued operands are unresolved.
  return N->isDistinct() ? 2 : 3;
}

void ValueEnumerator::organizeMetadata() {
  assert(MetadataMap.size() == MDs.size() &&
         "Metadata map and vector out of sync");

  if (MDs.empty())
    return;

  // Group by function ID and metadata kind, preserving the original ID
  // order within each group. MDs was populated in increasing ID order.
  SmallVector<MDIndex, 64> Order;
  SmallVector<uint64_t, 64> Groups;
  Groups.reserve(MDs.size());
  uint64_t Largest = 0;
  for (const Metadata *MD : MDs) {
    uint64_t FunctionID = MetadataMap.lookup(MD).F;
    uint64_t Group = 4 * FunctionID + getMetadataTypeOrder(MD);
    Groups.push_back(Group);
    Largest = std::max(Largest, Group);
  }

  // Function IDs come from the value table, so they can be sparse in a
  // module with many globals. Bound both time and memory for counting by
  // the metadata population, falling back to sorting for sparse IDs.
  Order.resize(MDs.size());
  if (Largest / 4 < MDs.size() && Largest < UINT32_MAX) {
    SmallVector<unsigned, 64> Offsets(Largest + 1);
    for (uint64_t Group : Groups)
      ++Offsets[Group];
    unsigned Start = 0;
    for (unsigned &Offset : Offsets) {
      unsigned Count = Offset;
      Offset = Start;
      Start += Count;
    }
    for (unsigned I = 0; I < Groups.size(); ++I) {
      uint64_t Group = Groups[I];
      MDIndex &Entry = Order[Offsets[Group]++];
      Entry.F = Group / 4;
      Entry.ID = I + 1;
    }
  } else {
    for (unsigned I = 0; I < Groups.size(); ++I) {
      Order[I].F = Groups[I] / 4;
      Order[I].ID = I + 1;
    }
    llvm::sort(Order, [&Groups](MDIndex L, MDIndex R) {
      return std::tie(Groups[L.ID - 1], L.ID) <
             std::tie(Groups[R.ID - 1], R.ID);
    });
  }

  // Rebuild MDs, index the metadata ranges for each function in FunctionMDs,
  // and fix up MetadataMap.
  std::vector<const Metadata *> OldMDs;
  MDs.swap(OldMDs);
  MDs.reserve(OldMDs.size());
  for (unsigned I = 0, E = Order.size(); I != E && !Order[I].F; ++I) {
    auto *MD = Order[I].get(OldMDs);
    MDs.push_back(MD);
    MetadataMap[MD].ID = I + 1;
    if (isa<MDString>(MD))
      ++NumMDStrings;
  }

  // Return early if there's nothing for the functions.
  if (MDs.size() == Order.size())
    return;

  // Build the function metadata ranges.
  MDRange R;
  FunctionMDs.reserve(OldMDs.size());
  unsigned PrevF = 0;
  for (unsigned I = MDs.size(), E = Order.size(), ID = MDs.size(); I != E;
       ++I) {
    unsigned F = Order[I].F;
    if (!PrevF) {
      PrevF = F;
    } else if (PrevF != F) {
      R.Last = FunctionMDs.size();
      std::swap(R, FunctionMDInfo[PrevF]);
      R.First = FunctionMDs.size();

      ID = MDs.size();
      PrevF = F;
    }

    auto *MD = Order[I].get(OldMDs);
    FunctionMDs.push_back(MD);
    MetadataMap[MD].ID = ++ID;
    if (isa<MDString>(MD))
      ++R.NumStrings;
  }
  R.Last = FunctionMDs.size();
  FunctionMDInfo[PrevF] = R;
}

void ValueEnumerator::incorporateFunctionMetadata(const Function &F) {
  NumModuleMDs = MDs.size();

  auto R = FunctionMDInfo.lookup(getValueID(&F) + 1);
  NumMDStrings = R.NumStrings;
  MDs.insert(MDs.end(), FunctionMDs.begin() + R.First,
             FunctionMDs.begin() + R.Last);
}

void ValueEnumerator::EnumerateValue(const Value *V) {
  assert(!V->getType()->isVoidTy() && "Can't insert void values!");
  assert(!isa<MetadataAsValue>(V) && "EnumerateValue doesn't handle Metadata!");

  // Check to see if it's already in!
  unsigned &ValueID = ValueMap[V];
  if (ValueID) {
    // Increment use count.
    Values[ValueID-1].second++;
    return;
  }

  if (auto *GO = dyn_cast<GlobalObject>(V))
    if (const Comdat *C = GO->getComdat())
      Comdats.insert(C);

  // Enumerate the type of this value.
  EnumerateType(V->getType());

  if (const Constant *C = dyn_cast<Constant>(V)) {
    if (isa<GlobalValue>(C)) {
      // Initializers for globals are handled explicitly elsewhere.
    } else if (C->getNumOperands()) {
      // If a constant has operands, enumerate them.  This makes sure that if a
      // constant has uses (for example an array of const ints), that they are
      // inserted also.

      // We prefer to enumerate them with values before we enumerate the user
      // itself.  This makes it more likely that we can avoid forward references
      // in the reader.  We know that there can be no cycles in the constants
      // graph that don't go through a global variable.
      for (const Use &U : C->operands())
        if (!isa<BasicBlock>(U)) // Don't enumerate BB operand to BlockAddress.
          EnumerateValue(U);
      if (auto *CE = dyn_cast<ConstantExpr>(C)) {
        if (CE->getOpcode() == Instruction::ShuffleVector)
          EnumerateValue(CE->getShuffleMaskForBitcode());
        if (auto *GEP = dyn_cast<GEPOperator>(CE))
          EnumerateType(GEP->getSourceElementType());
      }

      // Finally, add the value.  Doing this could make the ValueID reference be
      // dangling, don't reuse it.
      Values.push_back(std::make_pair(V, 1U));
      ValueMap[V] = Values.size();
      return;
    }
  }

  // Add the value.
  Values.push_back(std::make_pair(V, 1U));
  ValueID = Values.size();
}


void ValueEnumerator::EnumerateTypeImpl(Type *Ty) {
  unsigned *TypeID = &TypeMap[Ty];

  // We've already seen this type.
  if (*TypeID)
    return;

  // If it is a non-anonymous struct, mark the type as being visited so that we
  // don't recursively visit it.  This is safe because we allow forward
  // references of these in the bitcode reader.
  if (StructType *STy = dyn_cast<StructType>(Ty))
    if (!STy->isLiteral())
      *TypeID = ~0U;

  // Enumerate all of the subtypes before we enumerate this type.  This ensures
  // that the type will be enumerated in an order that can be directly built.
  for (Type *SubTy : Ty->subtypes())
    EnumerateType(SubTy);

  // Refresh the TypeID pointer in case the table rehashed.
  TypeID = &TypeMap[Ty];

  // Check to see if we got the pointer another way.  This can happen when
  // enumerating recursive types that hit the base case deeper than they start.
  //
  // If this is actually a struct that we are treating as forward ref'able,
  // then emit the definition now that all of its contents are available.
  if (*TypeID && *TypeID != ~0U)
    return;

  // Add this type now that its contents are all happily enumerated.
  Types.push_back(Ty);

  *TypeID = Types.size();
}

// Enumerate the types for the specified value.  If the value is a constant,
// walk through it, enumerating the types of the constant.
void ValueEnumerator::EnumerateOperandType(const Value *V) {
  EnumerateType(V->getType());

  assert(!isa<MetadataAsValue>(V) && "Unexpected metadata operand");

  const Constant *C = dyn_cast<Constant>(V);
  if (!C)
    return;

  // If this constant is already enumerated, ignore it, we know its type must
  // be enumerated.
  if (isa<ConstantData>(C) || ValueMap.count(C))
    return;

  // This constant may have operands, make sure to enumerate the types in
  // them.
  for (const Value *Op : C->operands()) {
    // Don't enumerate basic blocks here, this happens as operands to
    // blockaddress.
    if (isa<BasicBlock>(Op))
      continue;

    EnumerateOperandType(Op);
  }
  if (auto *CE = dyn_cast<ConstantExpr>(C)) {
    if (CE->getOpcode() == Instruction::ShuffleVector)
      EnumerateOperandType(CE->getShuffleMaskForBitcode());
    if (CE->getOpcode() == Instruction::GetElementPtr)
      EnumerateType(cast<GEPOperator>(CE)->getSourceElementType());
  }
}

void ValueEnumerator::EnumerateAttributes(AttributeList PAL) {
  if (PAL.isEmpty()) return;  // null is always 0.

  // Do a lookup.
  unsigned &Entry = AttributeListMap[PAL];
  if (Entry)
    return;
  AttributeLists.push_back(PAL);
  Entry = AttributeLists.size();

  // Do lookups for all attribute groups.
  for (unsigned i : PAL.indexes()) {
    AttributeSet AS = PAL.getAttributes(i);
    if (!AS.hasAttributes())
      continue;
    IndexAndAttrSet Pair = {i, AS};
    unsigned &Entry = AttributeGroupMap[Pair];
    if (Entry == 0) {
      AttributeGroups.push_back(Pair);
      Entry = AttributeGroups.size();

      for (Attribute Attr : AS) {
        if (Attr.isTypeAttribute())
          EnumerateType(Attr.getValueAsType());
      }
    }
  }
}

void ValueEnumerator::incorporateFunction(const Function &F) {
  NumModuleValues = Values.size();

  // Add global metadata to the function block.  This doesn't include
  // LocalAsMetadata.
  incorporateFunctionMetadata(F);

  // Adding function arguments to the value table.
  for (const auto &I : F.args()) {
    EnumerateValue(&I);
    if (I.hasAttribute(Attribute::ByVal))
      EnumerateType(I.getParamByValType());
    else if (I.hasAttribute(Attribute::StructRet))
      EnumerateType(I.getParamStructRetType());
    else if (I.hasAttribute(Attribute::ByRef))
      EnumerateType(I.getParamByRefType());
  }
  FirstFuncConstantID = Values.size();

  SmallVector<LocalAsMetadata *, 8> FnLocalMDVector;
  SmallVector<DIArgList *, 8> ArgListMDVector;

  auto AddFnLocalMetadata = [&](Metadata *MD) {
    if (!MD)
      return;
    if (auto *Local = dyn_cast<LocalAsMetadata>(MD)) {
      // Enumerate metadata after the instructions they might refer to.
      FnLocalMDVector.push_back(Local);
    } else if (auto *ArgList = dyn_cast<DIArgList>(MD)) {
      ArgListMDVector.push_back(ArgList);
      for (ValueAsMetadata *VMD : ArgList->getArgs()) {
        if (auto *Local = dyn_cast<LocalAsMetadata>(VMD)) {
          // Enumerate metadata after the instructions they might refer
          // to.
          FnLocalMDVector.push_back(Local);
        }
      }
    }
  };

  // Add function-level constants and collect references to local metadata in
  // the same operand walk. Defer assigning metadata IDs until all instruction
  // values have been numbered.
  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      for (const Use &OI : I.operands()) {
        if ((isa<Constant>(OI) && !isa<GlobalValue>(OI)) || isa<InlineAsm>(OI))
          EnumerateValue(OI);
        else if (auto *MD = dyn_cast<MetadataAsValue>(&OI))
          AddFnLocalMetadata(MD->getMetadata());
      }
      /// RemoveDIs: Add non-instruction function-local metadata uses.
      for (DbgVariableRecord &DVR : filterDbgVars(I.getDbgRecordRange())) {
        assert(DVR.getRawLocation() &&
               "DbgVariableRecord location unexpectedly null");
        AddFnLocalMetadata(DVR.getRawLocation());
        if (DVR.isDbgAssign()) {
          assert(DVR.getRawAddress() &&
                 "DbgVariableRecord location unexpectedly null");
          AddFnLocalMetadata(DVR.getRawAddress());
        }
      }
      if (auto *SVI = dyn_cast<ShuffleVectorInst>(&I))
        EnumerateValue(SVI->getShuffleMaskForBitcode());
      if (auto *SI = dyn_cast<SwitchInst>(&I)) {
        for (const auto &Case : SI->cases())
          EnumerateValue(Case.getCaseValue());
      }
    }
    BasicBlocks.push_back(&BB);
    ValueMap[&BB] = BasicBlocks.size();
  }

  // Optimize the constant layout.
  OptimizeConstants(FirstFuncConstantID, Values.size());

  // Add the function's parameter attributes so they are available for use in
  // the function's instruction.
  EnumerateAttributes(F.getAttributes());

  FirstInstID = Values.size();

  // Add all of the instructions.
  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      if (!I.getType()->isVoidTy()) {
        // Instruction definitions are unique and the module walk already
        // enumerated all result types.
        Values.emplace_back(&I, 1U);
        ValueMap[&I] = Values.size();
      }
    }
  }

  // Add all of the function-local metadata.
  for (const LocalAsMetadata *Local : FnLocalMDVector) {
    // At this point, every local values have been incorporated, we shouldn't
    // have a metadata operand that references a value that hasn't been seen.
    assert(ValueMap.count(Local->getValue()) &&
           "Missing value for metadata operand");
    EnumerateFunctionLocalMetadata(F, Local);
  }
  // DIArgList entries must come after function-local metadata, as it is not
  // possible to forward-reference them.
  for (const DIArgList *ArgList : ArgListMDVector)
    EnumerateFunctionLocalListMetadata(F, ArgList);
}

void ValueEnumerator::purgeFunction() {
  /// Remove purged values from the ValueMap.
  for (const auto &V : llvm::drop_begin(Values, NumModuleValues))
    ValueMap.erase(V.first);
  for (const Metadata *MD : llvm::drop_begin(MDs, NumModuleMDs))
    MetadataMap.erase(MD);
  for (const BasicBlock *BB : BasicBlocks)
    ValueMap.erase(BB);

  Values.resize(NumModuleValues);
  MDs.resize(NumModuleMDs);
  BasicBlocks.clear();
  NumMDStrings = 0;
}

static void IncorporateFunctionInfoGlobalBBIDs(const Function *F,
                                 DenseMap<const BasicBlock*, unsigned> &IDMap) {
  unsigned Counter = 0;
  for (const BasicBlock &BB : *F)
    IDMap[&BB] = ++Counter;
}

/// getGlobalBasicBlockID - This returns the function-specific ID for the
/// specified basic block.  This is relatively expensive information, so it
/// should only be used by rare constructs such as address-of-label.
unsigned ValueEnumerator::getGlobalBasicBlockID(const BasicBlock *BB) const {
  unsigned &Idx = GlobalBasicBlockIDs[BB];
  if (Idx != 0)
    return Idx-1;

  IncorporateFunctionInfoGlobalBBIDs(BB->getParent(), GlobalBasicBlockIDs);
  return getGlobalBasicBlockID(BB);
}

uint64_t ValueEnumerator::computeBitsRequiredForTypeIndices() const {
  return Log2_32_Ceil(getTypes().size() + 1);
}
