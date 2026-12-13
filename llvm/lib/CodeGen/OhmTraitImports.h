//===- OhmTraitImports.h - Relocatable Rust method imports ------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_CODEGEN_OHMTRAITIMPORTS_H
#define LLVM_LIB_CODEGEN_OHMTRAITIMPORTS_H

#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"

namespace llvm {
class CallBase;
struct MachineAlias;
class Module;
namespace ohm {
/// Save a machine-only witness for a repeated hidden static, or reconstruct
/// its object when one isolated call uses a new declaration instead. Use only
/// after optimization under the ordinary line-object diagnostic observation.
bool splitDataStatic(Module &M, StringRef PriorObject, StringRef Manifest,
                     std::string &Saved, SmallVectorImpl<char> &Output);

LLVM_ABI bool rebindMachineAliases(StringRef Object, unsigned OldCount,
                                   ArrayRef<MachineAlias> Aliases,
                                   SmallVectorImpl<char> &Output);
/// Recognize the x86-64 optimization barrier with one integer register input.
bool isRegisterBarrier(const CallBase &CB);

/// Compute a closed line certificate with normalized paths for selected
/// direct method imports. Key selects candidate donors. Manifest retains
/// their complete proof and original import names for checked rebinding.
/// By default a signature requires at least one such import. A caller
/// interested in exact replay can also request a proof for an empty roster.
bool writeTraitImportSignature(const Module &M, SmallVectorImpl<char> &Key,
                               SmallVectorImpl<char> &Manifest,
                               function_ref<bool(StringRef)> ShouldProbe = {});

/// Match external generic trait imports whose only variation is the Rust
/// impl ordinal. The caller separately binds the exact names in Imports.
bool writeMachineImportSignature(const Module &M, SmallVectorImpl<char> &Key,
                                 SmallVectorImpl<char> &Imports);
bool rebindMachineImports(StringRef Object, StringRef Old, StringRef Current,
                          SmallVectorImpl<char> &Output);

/// Compare the old and new manifests, rebase DWARF and restore changed imports
/// in an LLVM-produced ELF object. The caller authenticates the old manifest
/// together with its object and matches the compiler invocation and target.
bool rebindTraitImports(StringRef Object, StringRef Old, StringRef Current,
                        SmallVectorImpl<char> &Output);
} // namespace ohm
} // namespace llvm
#endif
