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
#include <cstring>
#include <iterator>

namespace llvm::ohm {
// Isolate the data that changes when source lines move.
// Keep the addresses in IR but define the records in the assembler: neither
// the optimizer nor instruction selection can bake a donor line into code.
// With generated short and long descriptions a single edit often changes
// the two strings, their lengths, and subsequent caller lines. Move those
// pairs into fixed-size read-only sections alongside the location records.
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

  static constexpr unsigned ShortCap = 128, LongCap = 512;
  static constexpr StringLiteral HelpPrefix = ".rodata.ohm.loc.help.";
  // Exactly the bytes to install on a hit: length, text and zero padding.
  SmallVector<std::string, 0> Help;

  static StringRef literal(const GlobalVariable &G, unsigned Limit) {
    if (!G.hasInitializer())
      return {};
    auto *Data = dyn_cast<ConstantDataArray>(G.getInitializer());
    if (!Data || Data->getNumElements() > Limit || !Data->isString())
      return {};
    return Data->getAsString();
  }

  static bool directText(GlobalVariable &G, unsigned Size) {
    if (!ohm_location::immutable(G) || !plain(G) || G.getAlign() != Align(1) ||
        G.use_empty())
      return false;
    for (Use &U : G.uses()) {
      const Function *F;
      unsigned I;
      if (!ohm_location::passedToCallee(U, F, I))
        return false;
      auto *C = cast<CallBase>(U.getUser());
      if (C->getFunctionType() != F->getFunctionType() ||
          I + 2 != C->arg_size())
        return false;
      auto *Len = dyn_cast<ConstantInt>(C->getArgOperand(I + 1));
      if (!Len || !Len->getType()->isIntegerTy(64) || !Len->equalsInt(Size))
        return false;
      for (auto Attrs : {C->getAttributes().getParamAttrs(I + 1),
                         F->getAttributes().getParamAttrs(I + 1)})
        for (auto A : Attrs)
          if (A.isStringAttribute() || A.getKindAsEnum() != Attribute::NoUndef)
            return false;
    }
    return true;
  }

  // A short summary followed by the same text with additional paragraphs
  // is a good predictor of generated help text. This is a profitability
  // heuristic only. The actual operands at every call are checked above.
  static void summaries(Module &M, SmallVectorImpl<GlobalVariable *> &Pairs) {
    for (auto I = M.global_begin(), E = M.global_end(); I != E; ++I) {
      auto Short = literal(*I, ShortCap);
      if (Short.empty())
        continue;
      auto J = std::next(I);
      if (J == E)
        break;
      auto Long = literal(*J, LongCap);
      unsigned LongSize = Long.size();
      if (!Long.consume_front(Short))
        continue;
      Long.consume_front(".");
      if (!Long.starts_with("\n\n") || !directText(*I, Short.size()) ||
          !directText(*J, LongSize))
        continue;
      Pairs.push_back(&*I);
      Pairs.push_back(&*J);
      if (Pairs.size() >= 32)
        break;
      ++I;
    }
  }

  // Expose two symbols but keep the length and bytes in one section.
  // The capacity is private to the assembler: inlining the callee must
  // not let llvm.objectsize count the padding as part of the original
  // string. An external zero-length array gives no size guarantee.
  void putSummary(Module &M, GlobalVariable &G, raw_ostream &OS) {
    unsigned I = Help.size(), Cap = I % 2 ? LongCap : ShortCap;
    StringRef Text = literal(G, Cap);
    auto &CellBytes = Help.emplace_back(8 + Cap, char(0));
    support::endian::write64le(CellBytes.data(), Text.size());
    memcpy(CellBytes.data() + 8, Text.data(), Text.size());
    auto Name = ".Lohm.loc.help." + utostr(I);
    auto DataName = Name + ".data";
    OS << ".pushsection " << HelpPrefix << I << ",\"a\",@progbits\n.p2align 3\n"
       << Name << ":\n.quad " << Text.size() << "\n"
       << DataName << ":\n.byte ";
    interleaveComma(Text, OS, [&](unsigned char C) { OS << unsigned(C); });
    if (Text.size() != Cap)
      OS << "\n.zero " << (Cap - Text.size());
    OS << "\n.popsection\n";
    auto &Ctx = M.getContext();
    auto Declare = [&](Type *Ty, StringRef Symbol, Align Alignment) {
      auto *GV = new GlobalVariable(M, Ty, true, GlobalValue::ExternalLinkage,
                                    nullptr, Symbol, nullptr,
                                    GlobalVariable::NotThreadLocal, 0);
      GV->setDSOLocal(true);
      GV->setAlignment(Alignment);
      return GV;
    };
    auto *I64 = Type::getInt64Ty(Ctx);
    auto *Length = Declare(I64, Name, Align(8));
    auto *Bytes = ArrayType::get(Type::getInt8Ty(Ctx), 0);
    auto *Data = Declare(Bytes, DataName, Align(1));
    for (Use &U : G.uses()) {
      auto *C = cast<CallBase>(U.getUser());
      auto *N =
          new LoadInst(I64, Length, "", false, Align(8), C->getIterator());
      C->setArgOperand(C->getArgOperandNo(&U) + 1, N);
    }
    G.replaceAllUsesWith(Data);
    G.eraseFromParent();
  }

  std::string Assembly;

public:
  StringRef definitions() const { return Assembly; }

  /// On success the caller must append definitions() after taking the
  /// closed IR signature, even if the cache declines to enroll the object.
  void prepare(Module &M, CodeModel::Model Model,
               function_ref<void(StringRef)> ExtendKey, bool HasBarrier) {
    const Triple &T = M.getTargetTriple();
    if (T.getArch() != Triple::x86_64 || !T.isOSLinux() ||
        M.global_size() < 5 || !T.isOSBinFormatELF() ||
        Model != CodeModel::Small || M.getDataLayout().getPointerSize() != 8 ||
        !M.getDataLayout().isLittleEndian())
      return;

    SmallVector<GlobalVariable *, 0> Pairs;
    // Reserve this scan for units with substantial global data.
    if (M.global_size() >= 128 && M.getDataLayout().getIndexSize(0) == 8)
      summaries(M, Pairs);
    if (M.size() < 512 && Pairs.empty())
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
    if (!Pairs.empty()) {
      ExtendKey("ohm-help-pairs-v1");
      ExtendKey(utostr(Pairs.size()));
    }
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
    for (auto *G : Pairs)
      putSummary(M, *G, S);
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
    SmallVector<size_t> Offsets(Lines.size() + Help.size(), 0);
    for (const auto &Sec : (*Obj)->sections()) {
      auto Name = Sec.getName();
      if (!Name) {
        consumeError(Name.takeError());
        return false;
      }
      bool IsHelp = !Help.empty() && Name->consume_front(HelpPrefix);
      if (!IsHelp && !Name->consume_front(Prefix))
        continue;
      unsigned Index;
      if (Name->getAsInteger(10, Index) ||
          Index >= (IsHelp ? Help.size() : Lines.size()))
        return false;
      auto Data = Sec.getContents();
      if (!Data) {
        consumeError(Data.takeError());
        return false;
      }
      size_t Len = IsHelp ? Help[Index].size() : 24;
      if (IsHelp)
        Index += Lines.size();
      if (Offsets[Index] || Data->size() != Len)
        return false;
      uint64_t Start = object::ELFSectionRef(Sec).getOffset();
      if (Start > Object.size() || Object.size() - Start < Len ||
          Data->data() != Object.data() + Start)
        return false;
      Offsets[Index] = Start;
    }
    for (auto [Offset, Line] : zip(Offsets, Lines)) {
      if (!Offset || Offset > Object.size() - 24)
        return false;
      support::endian::write32le(Object.data() + Offset + 16, Line);
    }
    for (unsigned I = 0; I < Help.size(); ++I) {
      size_t Start = Offsets[Lines.size() + I];
      if (!Start)
        return false;
      memcpy(Object.data() + Start, Help[I].data(), Help[I].size());
    }
    return true;
  }
};

} // namespace llvm::ohm
#endif
