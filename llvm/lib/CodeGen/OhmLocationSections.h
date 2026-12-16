// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#ifndef LLVM_LIB_CODEGEN_OHMLOCATIONSECTIONS_H
#define LLVM_LIB_CODEGEN_OHMLOCATIONSECTIONS_H

#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/OhmCallerLocation.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Support/CodeGen.h"
#include "llvm/Support/Format.h"

namespace llvm::ohm {
// Isolate the data that changes when source lines move.
// Keep the addresses in IR but define the records in the assembler: neither
// the optimizer nor instruction selection can bake a donor line into code.
// On both a miss and a hit every byte but the fixed-width line words is
// determined by the closed input and the keyed file bytes and column numbers.
class LocationSections {
  static constexpr StringLiteral Prefix = ".data.rel.ro.ohm.loc.";
  SmallVector<uint32_t, 0> Lines;

  static bool plain(const GlobalVariable &G) {
    // Per-global models can require a different (e.g. large data) section.
    return !G.getCodeModel() && !G.hasAttributes() && !G.hasPartition() &&
           !G.hasImplicitSection() && !G.hasSanitizerMetadata() &&
           G.getVisibility() == GlobalValue::DefaultVisibility;
  }

  // Avoid affecting any use requiring an IR definition (e.g. an alias).
  static bool direct(const GlobalVariable &G) {
    return !G.use_empty() && all_of(G.uses(), [](const Use &U) {
      const Function *F;
      unsigned I;
      return isa<ReturnInst>(U.getUser()) ||
             ohm_location::passedToCallee(U, F, I);
    });
  }

  std::string Assembly;

public:
  StringRef definitions() const { return Assembly; }

  /// On success the caller must append definitions() after taking the
  /// closed IR signature, even if the cache declines to enroll the object.
  void prepare(Module &M, CodeModel::Model Model,
               function_ref<void(StringRef)> ExtendKey, bool HasBarrier) {
    const Triple &T = M.getTargetTriple();
    if (M.size() < 512 || T.getArch() != Triple::x86_64 || !T.isOSLinux() ||
        M.global_size() < 5 || !T.isOSBinFormatELF() ||
        Model != CodeModel::Small || M.getDataLayout().getPointerSize() != 8 ||
        !M.getDataLayout().isLittleEndian())
      return;

    // Moving even one call in a second file otherwise defeats a match for
    // the whole unit. Group by the actual global, not just the spelling:
    // two arrays with the same bytes need not have the same users.
    struct Entry {
      GlobalVariable *G;
      ohm_location::Record Record;
    };
    MapVector<const GlobalVariable *, SmallVector<Entry, 2>> Files;
    for (GlobalVariable &G : M.globals()) {
      auto R = ohm_location::readRecord(G);
      // Relative paths are more likely to be edited. Keep the large-group
      // exception for absolute paths in units with a register barrier.
      if (!R || (!HasBarrier && R->Path.starts_with("/")) ||
          R->File->getParent() != &M || !plain(G) || !direct(G) ||
          !G.getInitializer()->hasOneUse() ||
          G.getInitializer()->isUsedByMetadata())
        continue;
      Files[R->File].push_back({&G, *R});
    }
    Files.remove_if([&](const auto &KV) {
      return KV.second.front().Record.Path.starts_with("/") &&
             KV.second.size() < 256;
    });

    // Every reference to a selected filename must be through one of its
    // distinct record initializers. Bound the extra assembly and sections.
    size_t Count = 0, PathBytes = 0;
    for (auto &[File, Group] : Files) {
      if (!plain(*File) || !File->getAlign() ||
          !File->hasNUses(Group.size()))
        return;
      Count += Group.size();
      PathBytes += Group.front().Record.Path.size();
      if (Count > 4096 || PathBytes > 65536)
        return;
    }
    if (Count < 4)
      return;

    // ordinaryModule checked all inline assembly. Reserve the local symbol
    // namespace too, including asm-name escapes and private-name mangling.
    for (auto &V : M.global_values())
      if (V.getName().contains("ohm.loc."))
        return;
    for (auto &G : M.global_objects())
      if (G.hasSection() && G.getSection().contains("ohm.loc."))
        return;
    for (auto &C : M.getComdatSymbolTable())
      if (C.first().contains("ohm.loc."))
        return;
    ExtendKey("ohm-location-sections-v3");
    ExtendKey(utostr(Files.size()));
    raw_string_ostream S(Assembly);
    for (auto &[File, Group] : Files) {
      const auto &First = Group.front().Record;
      // Column-bearing records use a NUL-terminated name. Line-only records
      // use an exact byte array; keep it out of mergeable string sections.
      std::string Id = utostr(Lines.size());
      if (First.HasColumn)
        S << ".pushsection .rodata.str1.1.ohm.loc.file,\"aMS\",@progbits,1\n";
      else
        S << ".pushsection .rodata.ohm.loc." << Id << ",\"a\",@progbits\n";
      S << ".Lohm.loc.file." << Id << ":\n.byte ";
      StringRef Bytes =
          cast<ConstantDataArray>(File->getInitializer())->getAsString();
      interleaveComma(Bytes, S, [&](unsigned char C) { S << unsigned(C); });
      S << "\n.popsection\n";

      std::string Columns;
      for (auto &[G, R] : Group) {
        StringRef Tail = R.Tail->getAsString();
        uint32_t Line = support::endian::read32le(Tail.data() + 8);
        // The last four bytes are undef in line-only records.
        uint32_t Column = 0;
        if (R.HasColumn) {
          Column = support::endian::read32le(Tail.data() + 12);
          Columns.append(Tail.take_back(4));
        }
        auto Name = ".Lohm.loc." + utostr(Lines.size());
        // A separate relocation-bearing read-only section permits linker GC.
        S << ".pushsection " << Prefix << Lines.size()
          << ",\"aw\",@progbits\n"
             ".p2align 3\n"
          << Name << ":\n.quad .Lohm.loc.file." << Id << "," << R.Path.size()
          << "\n.long " << format_hex(Line, 10) << ',' << Column
          << "\n.popsection\n";
        Lines.push_back(Line);
        G->setName(Name);
        G->setInitializer(nullptr);
        G->setLinkage(GlobalValue::ExternalLinkage);
        G->setDSOLocal(true);
        G->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
      }
      const_cast<GlobalVariable *>(File)->removeDeadConstantUsers();
      // The non-empty column stream distinguishes the two layouts. Bind the
      // number of records even for groups without columns.
      ExtendKey(Bytes);
      ExtendKey(utostr(Group.size()));
      ExtendKey(Columns);
    }
  }

  // Only called on authenticated cache bytes, after normal DWARF and
  // import rebinding. The section suffix is the IR ordinal within the group.
  bool restore(std::string &Object) const {
    auto Obj =
        object::ObjectFile::createObjectFile(MemoryBufferRef(Object, ""));
    if (!Obj) {
      consumeError(Obj.takeError());
      return false;
    }
    if (!isa<object::ELF64LEObjectFile>(**Obj))
      return false;
    SmallVector<size_t> Offsets(Lines.size(), 0);
    for (const auto &Sec : (*Obj)->sections()) {
      auto Name = Sec.getName();
      if (!Name) {
        consumeError(Name.takeError());
        return false;
      }
      if (!Name->consume_front(Prefix))
        continue;
      unsigned Index;
      if (Name->getAsInteger(10, Index) || Index >= Lines.size() ||
          Offsets[Index])
        return false;
      auto Data = Sec.getContents();
      if (!Data) {
        consumeError(Data.takeError());
        return false;
      }
      if (Data->size() != 24)
        return false;
      uint64_t Start = object::ELFSectionRef(Sec).getOffset();
      if (Start > Object.size() || Object.size() - Start < 24 ||
          Data->data() != Object.data() + Start)
        return false;
      Offsets[Index] = Start + 16;
    }
    for (auto [Offset, Line] : zip(Offsets, Lines)) {
      if (!Offset || Offset > Object.size() - 4)
        return false;
      support::endian::write32le(Object.data() + Offset, Line);
    }
    return true;
  }
};

} // namespace llvm::ohm
#endif
