// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#ifndef LLVM_LIB_CODEGEN_OHMLOCATIONSECTIONS_H
#define LLVM_LIB_CODEGEN_OHMLOCATIONSECTIONS_H

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/OhmCallerLocation.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Support/CodeGen.h"
#include "llvm/Support/Format.h"

namespace llvm::ohm {
// Isolate the data that changes when lines move in one source file.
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

    // A relative path is more likely to name editable workspace code. Even
    // a handful of records for such a file can invalidate a large unit.
    // Pick the largest group, in module order, and leave unrelated constants
    // available to the optimizer.
    DenseMap<const GlobalVariable *, unsigned> Counts;
    SmallVector<std::pair<GlobalVariable *, ohm_location::Record>, 0> Records;
    const GlobalVariable *File = nullptr;
    unsigned Largest = 0;
    for (GlobalVariable &G : M.globals()) {
      auto R = ohm_location::readRecord(G);
      if (!R || R->File->getParent() != &M || !plain(G) || !direct(G) ||
          !G.getInitializer()->hasOneUse() ||
          G.getInitializer()->isUsedByMetadata())
        continue;
      unsigned N = ++Counts[R->File];
      Records.emplace_back(&G, *R);
      if (R->HasColumn && N > Largest &&
          (!R->Path.starts_with("/") || (HasBarrier && N >= 256))) {
        Largest = N;
        File = R->File;
      }
    }
    // Each record has a separate path operand (in a distinct initializer).
    // Only move a file if all its uses are accounted for.
    if (Largest < 4 || Largest > 4096 || !plain(*File) || !File->getAlign() ||
        !File->hasNUses(Largest))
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
    StringRef Bytes =
        cast<ConstantDataArray>(File->getInitializer())->getAsString();
    if (Bytes.size() > 4096)
      return;

    // A line-only record uses the same spelling without the terminating NUL.
    // Keep distinct arrays and account for every use of each independently.
    const GlobalVariable *Bare = nullptr;
    for (auto &[G, R] : Records) {
      if (!R.HasColumn && R.Path == Bytes.drop_back() && plain(*R.File) &&
          R.File->getAlign() && Counts[R.File] <= 4096 - Largest &&
          R.File->hasNUses(Counts[R.File])) {
        Bare = R.File;
        break;
      }
    }

    raw_string_ostream S(Assembly);
    auto EmitBytes = [&](StringRef Name, StringRef Data) {
      S << ".Lohm.loc." << Name << ":\n.byte ";
      for (unsigned char C : Data.drop_back())
        S << unsigned(C) << ',';
      S << unsigned(static_cast<unsigned char>(Data.back()))
        << "\n.popsection\n";
    };
    S << ".pushsection .rodata.str1.1.ohm.loc.file,\"aMS\",@progbits,1\n";
    EmitBytes("file", Bytes);
    if (Bare) {
      S << ".pushsection .rodata.ohm.loc.bare,\"a\",@progbits\n";
      EmitBytes("bare", Bytes.drop_back());
    }
    // Key the layout as well as the fixed part of every emitted record.
    std::string Layout;
    for (auto &[G, R] : Records) {
      if (R.File != File && R.File != Bare)
        continue;
      StringRef Tail = R.Tail->getAsString();
      uint32_t Line = support::endian::read32le(Tail.data() + 8);
      uint32_t Column = 0; // The last four bytes are undef in line-only records.
      Layout.push_back(R.HasColumn);
      if (R.HasColumn) {
        Column = support::endian::read32le(Tail.data() + 12);
        Layout.append(Tail.take_back(4));
      }
      auto Name = ".Lohm.loc." + utostr(Lines.size());
      // A separate relocation-bearing read-only section permits linker GC.
      S << ".pushsection " << Prefix << Lines.size()
        << ",\"aw\",@progbits\n"
           ".p2align 3\n"
        << Name << ":\n.quad .Lohm.loc." << (R.HasColumn ? "file" : "bare")
        << "," << R.Path.size() << "\n.long "
        << format_hex(Line, 10) << ',' << Column << "\n.popsection\n";
      Lines.push_back(Line);
      G->setName(Name);
      G->setInitializer(nullptr);
      G->setLinkage(GlobalValue::ExternalLinkage);
      G->setDSOLocal(true);
      G->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
    }
    const_cast<GlobalVariable *>(File)->removeDeadConstantUsers();
    if (Bare)
      const_cast<GlobalVariable *>(Bare)->removeDeadConstantUsers();
    ExtendKey("ohm-location-sections-v2");
    ExtendKey(Bytes);
    ExtendKey(Layout);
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
