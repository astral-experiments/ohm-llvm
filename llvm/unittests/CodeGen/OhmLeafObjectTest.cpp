//===- OhmLeafObjectTest.cpp - Reuse across enum edits --------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "../../lib/CodeGen/OhmLeafObject.h"
#include "llvm/Bitcode/ClosedModuleHash.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Target/TargetMachine.h"
#include "gtest/gtest.h"

using namespace llvm;

namespace {

constexpr StringLiteral X86("x86_64-unknown-linux-gnu");
constexpr StringLiteral Name = "_RNvC4test4leaf";
constexpr StringLiteral Sibling = "_RNvC4test5other";
enum class Other { SameValue, Forward, Alias };

std::unique_ptr<Module> rules(LLVMContext &C, unsigned Literal,
                              unsigned Upper = 974,
                              Other Kind = Other::SameValue) {
  auto M = std::make_unique<Module>("example", C);
  M->setTargetTriple(Triple(X86));
  IRBuilder<> B(C);
  auto make = [&](StringRef Symbol) {
    auto *Ty = FunctionType::get(B.getInt16Ty(), false);
    auto *F = Function::Create(Ty, GlobalValue::ExternalLinkage, Symbol, *M);
    ConstantRange Range(APInt(16, 0), APInt(16, Upper));
    F->addRetAttr(Attribute::get(C, Attribute::Range, Range));
    B.SetInsertPoint(BasicBlock::Create(C, "entry", F));
    return F;
  };
  auto *Leaf = make(Name);
  B.CreateRet(B.getInt16(Literal));
  if (Kind == Other::Alias)
    GlobalAlias::create(Leaf->getValueType(), 0, GlobalValue::ExternalLinkage,
                        Sibling, Leaf, M.get());
  else {
    make(Sibling);
    if (Kind == Other::Forward)
      B.CreateRet(B.CreateCall(Leaf));
    else
      B.CreateRet(B.getInt16(std::min(501u, Upper - 1)));
  }
  return M;
}

TEST(OhmLeafInput, RoundsRangesOnTheActualDonorAndRestoresTheLiteral) {
  LLVMContext C;
  auto M = rules(C, 501);
  EXPECT_TRUE(ohm_leaf::candidate(*M));
  EXPECT_FALSE(ohm_leaf::prepare(*M, "session").empty());
  auto *F = M->getFunction(Name);
  auto Attr = F->getAttributes().getRetAttrs().getAttribute(Attribute::Range);
  EXPECT_EQ(Attr.getValueAsConstantRange().getUpper(), APInt(16, 976));
  auto *Ret = cast<ReturnInst>(&F->getEntryBlock().front());
  EXPECT_EQ(cast<ConstantInt>(Ret->getReturnValue())->getZExtValue(), 501u);
}

TEST(OhmLeafInput, PreservesOtherRangesAndDeclinesAmbiguousTagSizes) {
  for (bool RustSymbol : {false, true}) {
    LLVMContext C;
    auto M = rules(C, 501);
    auto *Other = M->getFunction(Sibling);
    if (!RustSymbol)
      Other->setName("other");
    auto Range = Attribute::get(C, Attribute::Range,
                                ConstantRange(APInt(16, 0), APInt(16, 701)));
    Other->removeRetAttr(Attribute::Range);
    Other->addRetAttr(Range);
    EXPECT_EQ(ohm_leaf::prepare(*M, "session").empty(), RustSymbol);
    EXPECT_EQ(
        Other->getAttributes().getRetAttrs().getAttribute(Attribute::Range),
        Range);
  }
}

TEST(OhmLeafInput, RejectsStackProtection) {
  for (auto Attr :
       {Attribute::SafeStack, Attribute::StackProtect,
        Attribute::StackProtectStrong, Attribute::StackProtectReq}) {
    LLVMContext C;
    auto M = rules(C, 501);
    M->getFunction(Sibling)->addFnAttr(Attr);
    EXPECT_TRUE(ohm_leaf::prepare(*M, "session").empty());
  }
}

enum class Transfer { Direct, Compared, Returned, CallSiteRange };

std::string transferKey(unsigned Upper, Transfer Kind) {
  LLVMContext C;
  auto M = rules(C, 501, Upper);
  IRBuilder<> B(C);
  auto *Ty = B.getInt16Ty();
  auto *Source = Function::Create(FunctionType::get(Ty, false),
                                  GlobalValue::ExternalLinkage, "_Rsource", *M);
  auto *Sink = Function::Create(FunctionType::get(Ty, {Ty}, false),
                                GlobalValue::ExternalLinkage, "_Rsink", *M);
  Attribute Tag =
      M->getFunction(Name)->getAttributes().getRetAttr(Attribute::Range);
  Source->addRetAttr(Tag);
  Sink->addParamAttr(0, Tag);
  if (Kind == Transfer::Returned)
    Sink->addParamAttr(0, Attribute::Returned);
  auto *Caller = Function::Create(FunctionType::get(B.getInt1Ty(), false),
                                  GlobalValue::ExternalLinkage, "caller", *M);
  B.SetInsertPoint(BasicBlock::Create(C, "entry", Caller));
  auto *Value = B.CreateCall(Source);
  if (Kind == Transfer::CallSiteRange)
    Value->addRetAttr(Attribute::get(
        C, Attribute::Range, ConstantRange(APInt(16, 0), APInt(16, 974))));
  auto *Result = B.CreateCall(Sink, {Value});
  B.CreateRet(B.CreateICmpUGE(Kind == Transfer::Compared ? Value : Result,
                              B.getInt16(974)));
  return ohm_leaf::prepare(*M, "session");
}

TEST(OhmLeafInput, ProjectsOnlyOpaqueTagTransfers) {
  std::string Key = transferKey(974, Transfer::Direct);
  ASSERT_FALSE(Key.empty());
  EXPECT_EQ(Key, transferKey(975, Transfer::Direct));
  for (auto Kind :
       {Transfer::Compared, Transfer::Returned, Transfer::CallSiteRange})
    EXPECT_TRUE(transferKey(974, Kind).empty());
}

enum class LoadUse {
  MaskAndShift,
  Compared,
  WiderMask,
  SmallerShift,
  Collision
};

std::string loadKey(unsigned Upper, LoadUse Kind) {
  LLVMContext C;
  auto M = rules(C, 501, Upper);
  IRBuilder<> B(C);
  auto *F =
      Function::Create(FunctionType::get(B.getInt64Ty(), {B.getPtrTy()}, false),
                       GlobalValue::ExternalLinkage, "reader", *M);
  B.SetInsertPoint(BasicBlock::Create(C, "entry", F));
  auto Load = [&](IntegerType *Ty, unsigned Bound) {
    auto *V = B.CreateLoad(Ty, F->getArg(0));
    auto *Range =
        MDTuple::get(C, {ConstantAsMetadata::get(ConstantInt::get(Ty, 0)),
                         ConstantAsMetadata::get(ConstantInt::get(Ty, Bound))});
    V->setMetadata(LLVMContext::MD_range, Range);
    return V;
  };
  Value *V = B.CreateZExt(Load(B.getInt16Ty(), Upper), B.getInt64Ty());
  Value *Word = B.CreateLShr(V, Kind == LoadUse::SmallerShift ? 1 : 6);
  Value *Bit = B.CreateAnd(V, Kind == LoadUse::WiderMask ? 1023 : 63);
  Value *Result = B.CreateOr(Word, Bit);
  if (Kind == LoadUse::Compared)
    Result = B.CreateSelect(B.CreateICmpUGE(V, B.getInt64(974)), B.getInt64(0),
                            Result);
  if (Kind == LoadUse::Collision)
    Result = B.CreateOr(
        Result, B.CreateZExt(Load(B.getInt32Ty(), 976), B.getInt64Ty()));
  B.CreateRet(Result);
  return ohm_leaf::prepare(*M, "session");
}

TEST(OhmLeafInput, ProjectsOnlyLoadsWithEquivalentMasksAndShifts) {
  std::string Key = loadKey(974, LoadUse::MaskAndShift);
  ASSERT_FALSE(Key.empty());
  EXPECT_EQ(Key, loadKey(975, LoadUse::MaskAndShift));
  for (auto Kind :
       {LoadUse::Compared, LoadUse::WiderMask, LoadUse::SmallerShift})
    EXPECT_TRUE(loadKey(974, Kind).empty());
}

TEST(OhmLeafInput, KeepsRangesDistinguishableWhenNarrowingLoads) {
  // SelectionDAG can truncate [0, 976) on the i32 load to i16. Preserve
  // the distinct range of the first load when memory nodes are merged.
  EXPECT_TRUE(loadKey(974, LoadUse::Collision).empty());
}

enum class SentinelUse {
  Equal,
  Different,
  ComparedToZero,
  Ordered,
  AdditionalUse,
  RepeatLoad,
  RepeatField,
  NegativeOffset,
  Identity,
  Copy,
  ReadCopy,
  Nested,
  Move,
  AliasedArgument,
  Volatile,
  NoNoundef,
  OpenContext
};

std::string sentinelKey(unsigned Upper, SentinelUse Use) {
  LLVMContext C;
  auto M = rules(C, 501, Upper);
  IRBuilder<> B(C);
  auto *Ty =
      FunctionType::get(B.getInt1Ty(), {B.getPtrTy(), B.getPtrTy()}, false);
  auto *F = Function::Create(Ty, GlobalValue::ExternalLinkage, "reader", *M);
  B.SetInsertPoint(BasicBlock::Create(C, "entry", F));
  auto *Base = F->getArg(0);
  Base->addAttr(Attribute::NoAlias);
  // GEP sign-extends narrow indices. An i8 -1 is not byte offset 255.
  auto *Index = Use == SentinelUse::NegativeOffset ? B.getInt8(-1)
                                                   : B.getInt64(8);
  auto *Field = B.CreateInBoundsGEP(B.getInt8Ty(), Base, Index);
  auto *Load = B.CreateLoad(B.getInt16Ty(), Field);
  auto *Sentinel = B.getInt16(-1);
  auto *Range = MDTuple::get(C, {ConstantAsMetadata::get(Sentinel),
                                 ConstantAsMetadata::get(B.getInt16(Upper))});
  Load->setMetadata(LLVMContext::MD_range, Range);
  if (Upper != 976)
    MetadataAsValue::get(C, Range);
  Load->setVolatile(Use == SentinelUse::Volatile);
  if (Use != SentinelUse::NoNoundef)
    Load->setMetadata(LLVMContext::MD_noundef, MDTuple::get(C, {}));

  auto Predicate = ICmpInst::ICMP_EQ;
  if (Use == SentinelUse::Different)
    Predicate = ICmpInst::ICMP_NE;
  if (Use == SentinelUse::Ordered)
    Predicate = ICmpInst::ICMP_ULT;
  auto *Test = B.CreateICmp(
      Predicate, Load, Use == SentinelUse::ComparedToZero ? B.getInt16(0)
                                                          : Sentinel);
  if (Use == SentinelUse::AdditionalUse)
    Test = B.CreateOr(Test, B.CreateICmpEQ(Load, B.getInt16(974)));
  auto Compare = [&](Value *Ptr) {
    auto *Other = B.CreateLoad(B.getInt16Ty(), Ptr);
    Test = B.CreateOr(Test, B.CreateICmpEQ(Other, B.getInt16(974)));
  };
  auto Read = [&](Value *Ptr) {
    Compare(B.CreateConstInBoundsGEP1_64(B.getInt8Ty(), Ptr, 8));
  };
  if (Use == SentinelUse::RepeatLoad)
    Compare(Field);
  if (Use == SentinelUse::RepeatField)
    Read(Base);
  if (Use == SentinelUse::Identity) {
    auto *ID = Function::Create(
        FunctionType::get(B.getPtrTy(), {B.getPtrTy()}, false),
        GlobalValue::InternalLinkage, "identity", *M);
    IRBuilder<> H(BasicBlock::Create(C, "entry", ID));
    H.CreateRet(ID->getArg(0));
    Read(B.CreateCall(ID, {Base}));
  }
  if (Use == SentinelUse::Copy || Use == SentinelUse::ReadCopy ||
      Use == SentinelUse::Move || Use == SentinelUse::Nested) {
    auto *Dest = B.CreateAlloca(B.getInt8Ty(), B.getInt32(16));
    if (Use == SentinelUse::Move)
      B.CreateMemMove(Dest, Align(1), Base, Align(1), 16);
    else
      B.CreateMemCpy(Dest, Align(1), Base, Align(1), 16);
    if (Use == SentinelUse::ReadCopy) {
      Read(Dest);
    } else {
      auto *SinkTy = FunctionType::get(B.getVoidTy(), {B.getPtrTy()}, false);
      auto *Sink = Function::Create(SinkTy, GlobalValue::ExternalLinkage,
                                    "consume", *M);
      if (Use == SentinelUse::Move) {
        B.CreateCall(Sink, {Dest});
      } else {
        // The copied tag is read in an internal consumer with a separately
        // checked bitset use. Another field is passed on by pointer.
        auto *Consume = Function::Create(SinkTy, GlobalValue::InternalLinkage,
                                         "read", *M);
        Consume->addParamAttr(0, Attribute::NoAlias);
        IRBuilder<> H(BasicBlock::Create(C, "entry", Consume));
        auto *Ptr = Consume->getArg(0);
        auto *At = H.CreateConstInBoundsGEP1_64(H.getInt8Ty(), Ptr, 8);
        auto *Tag = H.CreateLoad(H.getInt16Ty(), At);
        auto *Bounds = MDTuple::get(
            C, {ConstantAsMetadata::get(B.getInt16(0)),
                ConstantAsMetadata::get(B.getInt16(Upper))});
        Tag->setMetadata(LLVMContext::MD_range, Bounds);
        Tag->setMetadata(LLVMContext::MD_noundef, MDTuple::get(C, {}));
        H.CreateUDiv(H.CreateZExt(Tag, H.getInt64Ty()), H.getInt64(64));
        H.CreateURem(Tag, H.getInt16(64));
        auto *Sub = H.CreateConstInBoundsGEP1_64(H.getInt8Ty(), Ptr, 4);
        auto *ID = Function::Create(
            FunctionType::get(H.getPtrTy(), {H.getPtrTy()}, false),
            GlobalValue::InternalLinkage, "forward", *M);
        IRBuilder<> R(BasicBlock::Create(C, "entry", ID));
        R.CreateRet(ID->getArg(0));
        Value *Next = H.CreateCall(ID, {Sub});
        if (Use == SentinelUse::Nested) {
          // A second offset through the returned pointer reaches the tag.
          Next = H.CreateConstInBoundsGEP1_64(H.getInt8Ty(), Next, 4);
          H.CreateLoad(StructType::get(H.getInt16Ty()), Next);
        }
        H.CreateCall(Sink, {Next});
        H.CreateRetVoid();
        B.CreateCall(Consume, {Dest});
      }
    }
  }
  if (Use == SentinelUse::AliasedArgument) {
    Read(F->getArg(1));
    auto *Caller =
        Function::Create(FunctionType::get(B.getInt1Ty(), false),
                         GlobalValue::ExternalLinkage, "caller", *M);
    IRBuilder<> H(BasicBlock::Create(C, "entry", Caller));
    auto *Local = H.CreateAlloca(B.getInt8Ty(), B.getInt32(16));
    H.CreateRet(H.CreateCall(F, {Local, Local}));
  }
  B.CreateRet(Test);
  std::unique_ptr<Module> Other;
  if (Use == SentinelUse::OpenContext)
    Other = std::make_unique<Module>("other", C);

  auto Key = ohm_leaf::prepareEarly(*M, "session");
  auto *Anchor = M->getNamedMetadata("ohm.leaf.ranges");
  if (Use == SentinelUse::Equal || Use == SentinelUse::Different ||
      Use == SentinelUse::Copy) {
    EXPECT_FALSE(Key.empty());
    unsigned Rounded = alignTo(Upper, 16);
    EXPECT_EQ(getConstantRangeFromMetadata(
                  *Load->getMetadata(LLVMContext::MD_range)),
              ConstantRange(APInt::getAllOnes(16), APInt(16, Rounded)));
    EXPECT_NE(nullptr, Anchor);
    if (Anchor) {
      EXPECT_EQ(Use == SentinelUse::Copy ? 32u : 16u,
                Anchor->getNumOperands());
      for (auto *Bound : Anchor->operands())
        EXPECT_NE(nullptr, MetadataAsValue::getIfExists(C, Bound));
    }
    std::array<uint8_t, 32> Closed;
    EXPECT_TRUE(getClosedModuleHashV1(*M, Closed));
  } else {
    EXPECT_EQ(Range, Load->getMetadata(LLVMContext::MD_range));
    if (Use == SentinelUse::Nested) {
      EXPECT_FALSE(Key.empty());
      EXPECT_NE(nullptr, Anchor);
      if (Anchor)
        EXPECT_EQ(16u, Anchor->getNumOperands());
    } else {
      EXPECT_EQ(nullptr, Anchor);
    }
    if (Use == SentinelUse::OpenContext)
      EXPECT_TRUE(Key.empty());
  }
  return Key;
}

TEST(OhmLeafInput, EarlyProjectionOfOptionalEnumTests) {
  for (auto Use : {SentinelUse::Equal, SentinelUse::Different,
                   SentinelUse::Copy}) {
    auto Key = sentinelKey(974, Use);
    EXPECT_EQ(Key, sentinelKey(975, Use));
    EXPECT_EQ(Key, sentinelKey(976, Use));
    EXPECT_NE(Key, sentinelKey(977, Use));
  }
  for (auto Use : {SentinelUse::ComparedToZero, SentinelUse::Ordered,
                   SentinelUse::AdditionalUse, SentinelUse::Volatile,
                   SentinelUse::NoNoundef, SentinelUse::RepeatLoad,
                   SentinelUse::RepeatField, SentinelUse::NegativeOffset,
                   SentinelUse::Identity, SentinelUse::ReadCopy,
                   SentinelUse::Move, SentinelUse::AliasedArgument,
                   SentinelUse::Nested}) {
    auto Key = sentinelKey(974, Use);
    if (!Key.empty())
      EXPECT_NE(Key, sentinelKey(975, Use));
  }
  EXPECT_TRUE(sentinelKey(974, SentinelUse::OpenContext).empty());
}

enum class EarlyUse {
  Split,
  OtherComputation,
  Compare,
  Signed,
  Narrow,
  CallSiteRange,
  NonLocal,
  ExtraCaller,
  WrappedRange,
  DetachedRangeUser,
  Occupied,
  OpenContext
};

std::string earlyKey(unsigned Upper, EarlyUse Use = EarlyUse::Split) {
  LLVMContext C;
  auto M = rules(C, 501, Upper);
  IRBuilder<> B(C);
  auto *I16 = B.getInt16Ty();
  auto *I64 = B.getInt64Ty();
  auto *Leaf = M->getFunction(Name);
  Attribute Tag = Leaf->getAttributes().getRetAttr(Attribute::Range);
  auto Helper = [&](StringRef Name) {
    auto *F = Function::Create(FunctionType::get(I64, {I16}, false),
                               GlobalValue::InternalLinkage, Name, *M);
    F->addParamAttr(0, Tag);
    B.SetInsertPoint(BasicBlock::Create(C, "entry", F));
    return F;
  };
  auto *Split = Helper("split");
  Value *Arg = Split->getArg(0);
  unsigned K = Use == EarlyUse::Narrow ? 2 : 64;
  auto *Extended = B.CreateZExt(Arg, I64);
  Value *Index = Use == EarlyUse::Signed
                     ? B.CreateSDiv(Extended, B.getInt64(K))
                     : B.CreateUDiv(Extended, B.getInt64(K));
  Value *Bit = B.CreateZExt(B.CreateURem(Arg, B.getInt16(K)), I64);
  Value *Result = B.CreateAdd(Index, Bit);
  if (Use == EarlyUse::Compare)
    Result = B.CreateSelect(B.CreateICmpULT(Arg, B.getInt16(974)), Result, Bit);
  if (Use == EarlyUse::OtherComputation)
    Result = B.CreateAdd(Result, B.getInt64(1));
  B.CreateRet(Result);

  auto *Forward = Helper("forward");
  if (Use == EarlyUse::NonLocal)
    Forward->setLinkage(GlobalValue::ExternalLinkage);
  auto *Call = B.CreateCall(Split, {Forward->getArg(0)});
  if (Use == EarlyUse::CallSiteRange)
    Call->addParamAttr(0, Tag);
  B.CreateRet(Call);
  auto *Root = Function::Create(FunctionType::get(I64, {B.getPtrTy()}, false),
                                GlobalValue::ExternalLinkage, "reader", *M);
  B.SetInsertPoint(BasicBlock::Create(C, "entry", Root));
  auto *Load = B.CreateLoad(I16, Root->getArg(0));
  auto *MD = MDTuple::get(C, {ConstantAsMetadata::get(B.getInt16(0)),
                              ConstantAsMetadata::get(B.getInt16(Upper))});
  Load->setMetadata(LLVMContext::MD_range, MD);
  Load->setMetadata(LLVMContext::MD_noundef, MDTuple::get(C, {}));
  if (Use == EarlyUse::ExtraCaller)
    B.CreateCall(Forward, {B.getInt16(0)});
  B.CreateRet(B.CreateCall(Forward, {Load}));

  constexpr StringLiteral Anchor = "ohm.leaf.ranges";
  if (Use == EarlyUse::Occupied)
    M->getOrInsertNamedMetadata(Anchor)->addOperand(MD);
  std::unique_ptr<Module> Other;
  if (Use == EarlyUse::OpenContext)
    Other = std::make_unique<Module>("other", C);

  // Model the wrapper rustc can create for just the original bound.
  CallInst *Outside = nullptr;
  if (Use == EarlyUse::WrappedRange || Use == EarlyUse::DetachedRangeUser) {
    auto *Wrapped = MetadataAsValue::get(C, MD);
    if (Use == EarlyUse::DetachedRangeUser) {
      auto *Ty = FunctionType::get(B.getVoidTy(), {Wrapped->getType()}, false);
      Outside = CallInst::Create(Ty, PoisonValue::get(B.getPtrTy()), {Wrapped});
    }
  }
  std::string Proof = ohm_leaf::prepareEarly(*M, "session");
  if (Outside)
    Outside->deleteValue();
  unsigned Actual = Proof.empty() ? Upper : 976;
  EXPECT_EQ(Actual, getConstantRangeFromMetadata(
                        *Load->getMetadata(LLVMContext::MD_range))
                        .getUpper()
                        .getZExtValue());
  EXPECT_EQ(Actual, Leaf->getAttributes()
                        .getRetAttr(Attribute::Range)
                        .getValueAsConstantRange()
                        .getUpper()
                        .getZExtValue());
  for (auto *F : {Forward, Split})
    EXPECT_EQ(Actual, F->getAttributes()
                          .getParamAttr(0, Attribute::Range)
                          .getValueAsConstantRange()
                          .getUpper()
                          .getZExtValue());
  EXPECT_EQ(B.getInt16(501), Leaf->front().front().getOperand(0));
  if (Proof.empty()) {
    EXPECT_EQ(Use == EarlyUse::Occupied,
              M->getNamedMetadata(Anchor) != nullptr);
    if (Use == EarlyUse::Occupied && M->getNamedMetadata(Anchor))
      EXPECT_EQ(MD, M->getNamedMetadata(Anchor)->getOperand(0));
  } else {
    auto *Ranges = M->getNamedMetadata(Anchor);
    EXPECT_NE(nullptr, Ranges);
    if (Ranges)
      EXPECT_EQ(16u, Ranges->getNumOperands());
    if (Ranges && Use == EarlyUse::WrappedRange)
      for (auto *Range : Ranges->operands())
        EXPECT_NE(nullptr, MetadataAsValue::getIfExists(C, Range));
    // A subsequent proof still sees all rooted metadata in this context.
    std::array<uint8_t, 32> Closed;
    EXPECT_TRUE(getClosedModuleHashV1(*M, Closed));
  }
  return Proof;
}

TEST(OhmLeafInput, EarlyProjectionAccountsForRangeWrappers) {
  auto Key = earlyKey(974, EarlyUse::WrappedRange);
  ASSERT_FALSE(Key.empty());
  EXPECT_EQ(Key, earlyKey(975, EarlyUse::WrappedRange));
  EXPECT_EQ(Key, earlyKey(976));
  EXPECT_TRUE(earlyKey(974, EarlyUse::DetachedRangeUser).empty());
}

TEST(OhmLeafInput, EarlyTransfersRetainBothProjectionIntervals) {
  auto Key = earlyKey(974);
  ASSERT_FALSE(Key.empty());
  EXPECT_EQ(Key, earlyKey(975));
  EXPECT_EQ(Key, earlyKey(976));
  auto Other = earlyKey(975, EarlyUse::OtherComputation);
  ASSERT_FALSE(Other.empty());
  EXPECT_NE(Key, Other);
}

TEST(OhmLeafInput, EarlyMaskDoesNotHideMetadataObservers) {
  LLVMContext C;
  auto M = rules(C, 502);
  auto *Literal =
      cast<ConstantInt>(M->getFunction(Name)->front().front().getOperand(0));
  // Only the isolated return references this integer in the module.
  // Its detached metadata holder must remain visible to the context check.
  MDTuple::get(C, {ConstantAsMetadata::get(Literal)});
  ASSERT_TRUE(Literal->isUsedByMetadata());
  EXPECT_TRUE(ohm_leaf::prepareEarly(*M, "session").empty());
}

TEST(OhmLeafInput, EarlyRejectionRestoresInput) {
  for (auto Use :
       {EarlyUse::Compare, EarlyUse::Signed, EarlyUse::Narrow,
        EarlyUse::CallSiteRange, EarlyUse::NonLocal, EarlyUse::ExtraCaller,
        EarlyUse::Occupied, EarlyUse::OpenContext})
    EXPECT_TRUE(earlyKey(974, Use).empty());
  // Even when the upper bound is already aligned, validate the observation.
  EXPECT_TRUE(earlyKey(976, EarlyUse::Compare).empty());
}

TEST(OhmLeafInput, RefusesOtherTargetsAndSmallTags) {
  LLVMContext C;
  auto M = rules(C, 501);
  M->setTargetTriple(Triple("aarch64-unknown-linux-gnu"));
  EXPECT_FALSE(ohm_leaf::candidate(*M));
  M->setTargetTriple(Triple("x86_64-apple-darwin"));
  EXPECT_FALSE(ohm_leaf::candidate(*M));
  LLVMContext Small;
  EXPECT_FALSE(ohm_leaf::candidate(*rules(Small, 12, 256)));
}

class OhmLeafObject : public ::testing::Test {
protected:
  std::unique_ptr<TargetMachine> TM;
  void SetUp() override {
    InitializeNativeTarget();
    InitializeNativeTargetAsmPrinter();
    std::string Err;
    auto *Target = TargetRegistry::lookupTarget(Triple(X86), Err);
    if (!Target)
      GTEST_SKIP() << "Requires the x86 backend";
    TargetOptions Options;
    Options.FunctionSections = true;
    TM.reset(Target->createTargetMachine(Triple(X86), "x86-64", "", Options,
                                         Reloc::PIC_));
    ASSERT_TRUE(TM);
  }

  std::string emit(Module &M) {
    M.setDataLayout(TM->createDataLayout());
    legacy::PassManager PM;
    SmallVector<char, 0> Bytes;
    raw_svector_ostream Out(Bytes);
    if (TM->addPassesToEmitFile(PM, Out, nullptr,
                                CodeGenFileType::ObjectFile)) {
      ADD_FAILURE() << "Cannot emit an ELF object";
      return {};
    }
    PM.run(M);
    return Out.str().str();
  }
};

TEST_F(OhmLeafObject, EarlyReusePreservesWhichReturnsAreEqual) {
  // The sibling returns 501 throughout. LLVM can merge the two functions
  // when the edited return becomes 501, but not when it becomes 503.
  enum class Peer { Mangled, Exported, WiderExport };
  for (auto Kind : {Peer::Mangled, Peer::Exported, Peer::WiderExport}) {
    auto make = [Kind](LLVMContext &C, unsigned Value, unsigned Upper = 974) {
      auto M = rules(C, Value, Upper);
      auto *F = M->getFunction(Sibling);
      if (Kind != Peer::Mangled)
        F->setName("exported");
      if (Kind == Peer::WiderExport) {
        // The return ranges match only after projection.
        F->removeRetAttr(Attribute::Range);
        F->addRetAttr(Attribute::get(
            C, Attribute::Range, ConstantRange(APInt(16, 0), APInt(16, 976))));
      }
      return M;
    };

    LLVMContext Old, Equal, Distinct;
    auto Before = make(Old, 502);
    auto First = ohm_leaf::prepareEarly(*Before, "session");
    auto Donor = emit(*Before);
    auto Witness = ohm_leaf::enroll(First, Donor);
    ASSERT_FALSE(Witness.empty());

    auto Same = make(Equal, 501);
    auto SameProof = ohm_leaf::prepareEarly(*Same, "session");
    ASSERT_FALSE(SameProof.empty());
    EXPECT_TRUE(ohm_leaf::tryReuse(SameProof, Witness, Donor).empty());

    auto Renumbered = make(Distinct, 503, 975);
    auto Proof = ohm_leaf::prepareEarly(*Renumbered, "session");
    auto Actual = ohm_leaf::tryReuse(Proof, Witness, Donor);
    ASSERT_FALSE(Actual.empty());
    EXPECT_EQ(Actual, emit(*Renumbered));
  }
}

TEST_F(OhmLeafObject, MatchesAFreshObjectAfterOneOfTwoEqualReturnsChanges) {
  LLVMContext Old, Current;
  auto Before = rules(Old, 501);
  auto First = ohm_leaf::prepare(*Before, "session");
  auto Donor = emit(*Before);
  auto Witness = ohm_leaf::enroll(First, Donor);
  ASSERT_FALSE(Witness.empty());

  auto M = rules(Current, 502, 975);
  auto Proof = ohm_leaf::prepare(*M, "session");
  auto Actual = ohm_leaf::tryReuse(Proof, Witness, Donor);
  ASSERT_FALSE(Actual.empty());
  EXPECT_NE(Actual, Donor);
  EXPECT_EQ(Actual, emit(*M));
}

TEST_F(OhmLeafObject, RejectsMergedFunctions) {
  // These are two valid ways for LLVM to emit two identical literal
  // functions. With either representation, changing the common mov's
  // immediate would affect both functions.
  LLVMContext Old, Current;
  auto Before = rules(Old, 501);
  auto After = rules(Current, 502, 975);
  auto First = ohm_leaf::prepare(*Before, "session");
  auto Proof = ohm_leaf::prepare(*After, "session");
  for (auto Kind : {Other::Forward, Other::Alias}) {
    LLVMContext Folded;
    auto Equivalent = rules(Folded, 501, 976, Kind);
    auto Donor = emit(*Equivalent);
    auto Witness = ohm_leaf::enroll(First, Donor);
    ASSERT_FALSE(Witness.empty());
    EXPECT_TRUE(ohm_leaf::tryReuse(Proof, Witness, Donor).empty());
  }
}

TEST_F(OhmLeafObject, RejectsOtherInputsAndCorruptObjects) {
  LLVMContext Old, Current;
  auto Before = rules(Old, 501);
  auto First = ohm_leaf::prepare(*Before, "session");
  auto Donor = emit(*Before);
  auto Witness = ohm_leaf::enroll(First, Donor);
  ASSERT_FALSE(Witness.empty());
  auto M = rules(Current, 502, 975);
  auto OtherSession = ohm_leaf::prepare(*M, "other");
  EXPECT_TRUE(ohm_leaf::tryReuse(OtherSession, Witness, Donor).empty());

  LLVMContext Wider;
  auto Wide = rules(Wider, 502, 977);
  auto OtherBucket = ohm_leaf::prepare(*Wide, "session");
  EXPECT_TRUE(ohm_leaf::tryReuse(OtherBucket, Witness, Donor).empty());

  auto Proof = ohm_leaf::prepare(*M, "session");
  ASSERT_FALSE(ohm_leaf::tryReuse(Proof, Witness, Donor).empty());
  auto Corrupt = Donor;
  Corrupt.back() ^= 1;
  EXPECT_TRUE(ohm_leaf::tryReuse(Proof, Witness, Corrupt).empty());
  Witness.back() ^= 1;
  EXPECT_TRUE(ohm_leaf::tryReuse(Proof, Witness, Donor).empty());
  // Reseal the truncated object to exercise the ELF bounds checks.
  Donor.resize(Donor.size() / 2);
  Witness = ohm_leaf::enroll(First, Donor);
  EXPECT_TRUE(ohm_leaf::tryReuse(Proof, Witness, Donor).empty());
}
} // namespace
