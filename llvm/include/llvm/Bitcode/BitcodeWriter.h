//===- llvm/Bitcode/BitcodeWriter.h - Bitcode writers -----------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This header defines interfaces to write LLVM bitcode files/streams.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_BITCODE_BITCODEWRITER_H
#define LLVM_BITCODE_BITCODEWRITER_H

#include "llvm/ADT/StringRef.h"
#include "llvm/IR/ModuleSummaryIndex.h"
#include "llvm/MC/StringTableBuilder.h"
#include "llvm/Support/Allocator.h"
#include "llvm/Support/Compiler.h"
#include "llvm/Support/MemoryBufferRef.h"
#include <memory>
#include <vector>

namespace llvm {

class BitstreamWriter;
class Module;
class GlobalObject;
class raw_ostream;

struct DebugObjectSourceMap;
struct MachineUseState;

/// One immutable Rust caller record, in module global order.
struct MachineCaller {
  StringRef Global, FileGlobal, File;
  uint32_t Line, Column;
};

/// Serialize a closed, no-debug machine input with selected caller lines
/// projected out. The caller must exclude inline assembly, authenticate the
/// original words and validate the actual ELF references before rebinding.
/// This proof is for final machine emission only, never for optimization.
LLVM_ABI bool writeMachineCallerInput(
    const Module &M, SmallVectorImpl<char> &Buffer,
    function_ref<StringRef(const Function &)> Name,
    SmallVectorImpl<MachineCaller> &Callers);

/// Write a closed line certificate with projected declaration names.
LLVM_ABI bool writeProjectedDwarfLineCertificate(
    const Module &M, raw_ostream &Out,
    function_ref<StringRef(const Function &)> GetName);

/// Optionally omit inline assembly diagnostic locations from the certificate.
/// The caller must check that the assembly has no external inputs.
LLVM_ABI bool writeProjectedDwarfLineCertificate(
    const Module &M, raw_ostream &Out,
    function_ref<StringRef(const Function &)> GetName, bool OmitAsmLocations);

/// Serialize a closed optimizer input projecting only declaration spellings.
/// All optimizer use ordering restrictions still apply.
LLVM_ABI bool writeProjectedOptimizerInput(
    const Module &M, SmallVectorImpl<char> &Bytes,
    function_ref<StringRef(const Function &)> Name);

/// Serialize a machine input, projecting the names of external declarations.
/// The caller must bind each projected import separately before replay.
LLVM_ABI bool writeProjectedMachineInput(
    const Module &M, SmallVectorImpl<char> &Bytes,
    function_ref<StringRef(const Function &)> Name);

/// Also project selected external data declarations in the closed certificate.
LLVM_ABI bool writeProjectedDwarfImportCertificate(
    const Module &M, raw_ostream &Out,
    function_ref<StringRef(const GlobalObject &)> GetName, bool OmitAsmLocations);

/// The import cache can also bind one single-use local helper separately.
/// Its display and linkage name must be exclusive to its own subprogram.
LLVM_ABI bool writeProjectedDwarfHelperCertificate(
    const Module &M, raw_ostream &Out,
    function_ref<StringRef(const GlobalObject &)> GetName, bool OmitAsmLocations,
    const Function *Helper);

class BitcodeWriter {
  friend bool writeMachineCallerInput(
      const Module &, SmallVectorImpl<char> &,
      function_ref<StringRef(const Function &)>,
      SmallVectorImpl<MachineCaller> &);
  friend bool writeProjectedOptimizerInput(
      const Module &, SmallVectorImpl<char> &,
      function_ref<StringRef(const Function &)>);
  friend bool writeProjectedMachineInput(
      const Module &, SmallVectorImpl<char> &,
      function_ref<StringRef(const Function &)>);
  static bool writeObjectInput(
      const Module &, SmallVectorImpl<char> &, DebugObjectSourceMap *, bool,
      function_ref<StringRef(const Function &)>);
  friend bool writeDebugObjectBitcode(const Module &, SmallVectorImpl<char> &,
                                      DebugObjectSourceMap *, bool);
  void writeModuleImpl(const Module &, bool, const ModuleSummaryIndex *, bool,
                       ModuleHash *, DebugObjectSourceMap *,
                       MachineUseState *Uses = nullptr,
                       function_ref<StringRef(const Function &)> Name = {});

  friend bool writeProjectedDwarfHelperCertificate(
      const Module &M, raw_ostream &Out,
      function_ref<StringRef(const GlobalObject &)> GetName,
      bool OmitAsmLocations, const Function *Helper);
  friend bool writeClosedDwarfLineCertificateV1(const Module &, raw_ostream &);
  friend bool writeClosedCallerLineCertificateV1(const Module &, raw_ostream &);

  std::unique_ptr<BitstreamWriter> Stream;

  StringTableBuilder StrtabBuilder{StringTableBuilder::RAW};

  // Owns any strings created by the irsymtab writer until we create the
  // string table.
  BumpPtrAllocator Alloc;

  bool WroteStrtab = false, WroteSymtab = false;

  void writeBlob(unsigned Block, unsigned Record, StringRef Blob);

  std::vector<Module *> Mods;

public:
  /// Create a BitcodeWriter that writes to Buffer.
  LLVM_ABI BitcodeWriter(SmallVectorImpl<char> &Buffer);
  LLVM_ABI BitcodeWriter(raw_ostream &FS);

  LLVM_ABI ~BitcodeWriter();

  /// Attempt to write a symbol table to the bitcode file. This must be called
  /// at most once after all modules have been written.
  ///
  /// A reader does not require a symbol table to interpret a bitcode file;
  /// the symbol table is needed only to improve link-time performance. So
  /// this function may decide not to write a symbol table. It may so decide
  /// if, for example, the target is unregistered or the IR is malformed.
  LLVM_ABI void writeSymtab();

  /// Write the bitcode file's string table. This must be called exactly once
  /// after all modules and the optional symbol table have been written.
  LLVM_ABI void writeStrtab();

  /// Copy the string table for another module into this bitcode file. This
  /// should be called after copying the module itself into the bitcode file.
  LLVM_ABI void copyStrtab(StringRef Strtab);

  /// Write the specified module to the buffer specified at construction time.
  ///
  /// If \c ShouldPreserveUseListOrder, encode the use-list order for each \a
  /// Value in \c M.  These will be reconstructed exactly when \a M is
  /// deserialized.
  ///
  /// If \c Index is supplied, the bitcode will contain the summary index
  /// (currently for use in ThinLTO optimization).
  ///
  /// \p GenerateHash enables hashing the Module and including the hash in the
  /// bitcode (currently for use in ThinLTO incremental build).
  ///
  /// If \p ModHash is non-null, when GenerateHash is true, the resulting
  /// hash is written into ModHash. When GenerateHash is false, that value
  /// is used as the hash instead of computing from the generated bitcode.
  /// Can be used to produce the same module hash for a minimized bitcode
  /// used just for the thin link as in the regular full bitcode that will
  /// be used in the backend.
  LLVM_ABI void writeModule(const Module &M,
                            bool ShouldPreserveUseListOrder = false,
                            const ModuleSummaryIndex *Index = nullptr,
                            bool GenerateHash = false,
                            ModuleHash *ModHash = nullptr);

  /// Write the specified thin link bitcode file (i.e., the minimized bitcode
  /// file) to the buffer specified at construction time. The thin link
  /// bitcode file is used for thin link, and it only contains the necessary
  /// information for thin link.
  ///
  /// ModHash is for use in ThinLTO incremental build, generated while the
  /// IR bitcode file writing.
  LLVM_ABI void writeThinLinkBitcode(const Module &M,
                                     const ModuleSummaryIndex &Index,
                                     const ModuleHash &ModHash);

  LLVM_ABI void
  writeIndex(const ModuleSummaryIndex *Index,
             const ModuleToSummariesForIndexTy *ModuleToSummariesForIndex,
             const GVSummaryPtrSet *DecSummaries);
};

/// Write the specified module to the specified raw output stream.
///
/// For streams where it matters, the given stream should be in "binary"
/// mode.
///
/// If \c ShouldPreserveUseListOrder, encode the use-list order for each \a
/// Value in \c M.  These will be reconstructed exactly when \a M is
/// deserialized.
///
/// If \c Index is supplied, the bitcode will contain the summary index
/// (currently for use in ThinLTO optimization).
///
/// \p GenerateHash enables hashing the Module and including the hash in the
/// bitcode (currently for use in ThinLTO incremental build).
///
/// If \p ModHash is non-null, when GenerateHash is true, the resulting
/// hash is written into ModHash. When GenerateHash is false, that value
/// is used as the hash instead of computing from the generated bitcode.
/// Can be used to produce the same module hash for a minimized bitcode
/// used just for the thin link as in the regular full bitcode that will
/// be used in the backend.
LLVM_ABI void WriteBitcodeToFile(const Module &M, raw_ostream &Out,
                                 bool ShouldPreserveUseListOrder = false,
                                 const ModuleSummaryIndex *Index = nullptr,
                                 bool GenerateHash = false,
                                 ModuleHash *ModHash = nullptr);

/// Serialize an optimizer input with complete use-list ordering. An unused
/// literal slice constant may be represented by a private leaf record. Other
/// users outside ordinary bitcode require normal optimization.
LLVM_ABI bool writeClosedOptimizerInput(const Module &M,
                                        SmallVectorImpl<char> &Buffer);

/// Write the specified thin link bitcode file (i.e., the minimized bitcode
/// file) to the given raw output stream, where it will be written in a new
/// bitcode block. The thin link bitcode file is used for thin link, and it
/// only contains the necessary information for thin link.
///
/// ModHash is for use in ThinLTO incremental build, generated while the IR
/// bitcode file writing.
LLVM_ABI void writeThinLinkBitcodeToFile(const Module &M, raw_ostream &Out,
                                         const ModuleSummaryIndex &Index,
                                         const ModuleHash &ModHash);

/// Write the specified module summary index to the given raw output stream,
/// where it will be written in a new bitcode block. This is used when
/// writing the combined index file for ThinLTO. When writing a subset of the
/// index for a distributed backend, provide the \p ModuleToSummariesForIndex
/// map. \p DecSummaries specifies the set of summaries for which the
/// corresponding value should be imported as a declaration (prototype).
LLVM_ABI void writeIndexToFile(
    const ModuleSummaryIndex &Index, raw_ostream &Out,
    const ModuleToSummariesForIndexTy *ModuleToSummariesForIndex = nullptr,
    const GVSummaryPtrSet *DecSummaries = nullptr);

/// If EmbedBitcode is set, save a copy of the llvm IR as data in the
///  __LLVM,__bitcode section (.llvmbc on non-MacOS).
/// If available, pass the serialized module via the Buf parameter. If not,
/// pass an empty (default-initialized) MemoryBufferRef, and the serialization
/// will be handled by this API. The same behavior happens if the provided Buf
/// is not bitcode (i.e. if it's invalid data or even textual LLVM assembly).
/// If EmbedCmdline is set, the command line is also exported in
/// the corresponding section (__LLVM,_cmdline / .llvmcmd) - even if CmdArgs
/// were empty.
LLVM_ABI void embedBitcodeInModule(Module &M, MemoryBufferRef Buf,
                                   bool EmbedBitcode, bool EmbedCmdline,
                                   const std::vector<uint8_t> &CmdArgs);

} // end namespace llvm

#endif // LLVM_BITCODE_BITCODEWRITER_H
