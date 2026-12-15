// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#ifndef LLVM_IR_OHMCALLERLOCATION_H
#define LLVM_IR_OHMCALLERLOCATION_H

#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Endian.h"

namespace llvm {
namespace ohm_location {

struct Record {
  const GlobalVariable *File;
  const ConstantDataArray *Tail;
  StringRef Path;
  bool HasColumn;
};

inline bool immutable(const GlobalVariable &G) {
  return G.hasPrivateLinkage() && G.hasGlobalUnnamedAddr() && G.isConstant() &&
         G.hasInitializer() && !G.isThreadLocal() &&
         !G.isExternallyInitialized() && !G.hasSection() && !G.hasComdat() &&
         !G.getAddressSpace() && !G.hasMetadataOtherThanDebugLocAndGuid() &&
         !G.getMetadata(LLVMContext::MD_dbg) && !G.isUsedByMetadata();
}

inline std::optional<Record> readRecord(const GlobalVariable &G) {
  if (!immutable(G) || G.getAlign().valueOrOne() != Align(8))
    return std::nullopt;
  auto *S = dyn_cast<ConstantStruct>(G.getInitializer());
  if (!S || !S->getType()->isPacked() ||
      (S->getNumOperands() != 2 && S->getNumOperands() != 3))
    return std::nullopt;
  bool HasColumn = S->getNumOperands() == 2;
  if (!HasColumn) {
    auto *Padding = S->getOperand(2);
    auto *Ty = dyn_cast<ArrayType>(Padding->getType());
    if (!isa<UndefValue>(Padding) || isa<PoisonValue>(Padding) || !Ty ||
        Ty->getNumElements() != 4 || !Ty->getElementType()->isIntegerTy(8))
      return std::nullopt;
  }
  auto *File = dyn_cast<GlobalVariable>(S->getOperand(0));
  auto *Tail = dyn_cast<ConstantDataArray>(S->getOperand(1));
  if (!File || !immutable(*File) || File->getAlign().valueOrOne() != Align(1) ||
      !Tail || !Tail->isString() ||
      Tail->getNumElements() != (HasColumn ? 16 : 12))
    return std::nullopt;
  auto *Name = dyn_cast<ConstantDataArray>(File->getInitializer());
  if (!Name || !Name->isString() || Name->isCString() != HasColumn)
    return std::nullopt;
  StringRef Path = Name->getAsString().drop_back(HasColumn ? 1 : 0);
  if (Path.contains(char(0)))
    return std::nullopt;
  if (Path.empty() || Path.size() !=
                          support::endian::read64le(Tail->getAsString().data()))
    return std::nullopt;
  return Record{File, Tail, Path, HasColumn};
}

// For a normal Rust declaration, the x86 C ABI passes this operand as the
// address of the global. A memcpy, a known C library routine, an aggregate ABI
// argument, or arbitrary IR may inspect the initializer during lowering.
inline bool pointerAttributes(AttributeSet Attrs) {
  for (const Attribute &A : Attrs) {
    if (A.isStringAttribute())
      return false;
    switch (A.getKindAsEnum()) {
    case Attribute::Alignment:
    case Attribute::Captures:
    case Attribute::Dereferenceable:
    case Attribute::DereferenceableOrNull:
    case Attribute::NoAlias:
    case Attribute::NoFree:
    case Attribute::NoUndef:
    case Attribute::NonNull:
    case Attribute::ReadNone:
    case Attribute::ReadOnly:
    case Attribute::WriteOnly:
      break;
    default:
      return false;
    }
  }
  return true;
}

inline bool passedToCallee(const Use &U, const Function *&F, unsigned &I) {
  const auto *C = dyn_cast<CallBase>(U.getUser());
  if (!C || (!isa<CallInst>(C) && !isa<InvokeInst>(C)) ||
      C->hasOperandBundles() || !C->isArgOperand(&U) ||
      C->getCallingConv() != CallingConv::C)
    return false;
  F = C->getCalledFunction();
  if (!F || F->isIntrinsic() || !F->getName().starts_with("_R") ||
      F->isVarArg() || F->getCallingConv() != CallingConv::C)
    return false;
  I = C->getArgOperandNo(&U);
  return I < F->arg_size() &&
         F->getFunctionType()->getParamType(I)->isPointerTy() &&
         pointerAttributes(C->getAttributes().getParamAttrs(I)) &&
         pointerAttributes(F->getAttributes().getParamAttrs(I));
}

} // namespace ohm_location
} // namespace llvm
#endif
