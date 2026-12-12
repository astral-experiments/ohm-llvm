//===- DwarfLineCertificate.h - Normalize source locations for bitcode ----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_BITCODE_WRITER_DWARFLINECERTIFICATE_H
#define LLVM_LIB_BITCODE_WRITER_DWARFLINECERTIFICATE_H

#include "ValueEnumerator.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/BLAKE3.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

namespace {
class DwarfLineCertificate {
  using File = llvm::DIFile;
  using Metadata = llvm::Metadata;
  using MDString = llvm::MDString;

  llvm::SmallPtrSet<const Metadata *, 32> Visited;
  llvm::SmallPtrSet<const MDString *, 32> Checksums;
  llvm::SmallPtrSet<const MDString *, 32> OtherStrings;
  llvm::DenseMap<const File *, uint32_t> FileIds;
  llvm::DenseMap<uint64_t, uint32_t> LineRanks;
  std::vector<const File *> Files;
  std::vector<uint32_t> NextRank;
  std::vector<std::pair<uint32_t, uint32_t>> Lines;
  std::vector<uint8_t> MaskedStrings;
  llvm::SmallVector<uint32_t, 0> Records;
  llvm::BLAKE3 RecordHash;
  llvm::StringRef CompilationDirectory;
  bool Valid = true;
  llvm::DenseSet<const llvm::DILexicalBlock *> ProjectedColumns;

  void flushRecords() {
    RecordHash.update(llvm::ArrayRef(
        reinterpret_cast<const uint8_t *>(Records.data()),
        Records.size() * sizeof(Records[0])));
    Records.clear();
  }

  // DILocation::getMergedLocation may unwrap a lexical block file when it
  // combines instructions. A line originating in a different file can then
  // select a different output scope after an otherwise monotone source edit.
  static bool hasReplayableFile(const llvm::DILexicalBlockBase &Scope) {
    const File *F = Scope.getFile();
    if (llvm::isa<llvm::DILexicalBlockFile>(Scope) && !F)
      return false;
    auto *Parent = Scope.getRawScope();
    for (unsigned Depth = 0; Depth <= 128; ++Depth) {
      if (llvm::isa_and_nonnull<llvm::DISubprogram>(Parent))
        return true;
      const auto *Block =
          llvm::dyn_cast_or_null<llvm::DILexicalBlockBase>(Parent);
      if (!Block)
        return false;
      if (llvm::isa<llvm::DILexicalBlockFile>(Block))
        return F && F == Block->getFile();
      Parent = Block->getRawScope();
    }
    return false;
  }

  void visit(const Metadata *MD, unsigned Depth = 0) {
    if (!MD || !Visited.insert(MD).second)
      return;
    if (Depth > 128) {
      Valid = false;
      return;
    }

    const auto *Node = llvm::dyn_cast<llvm::MDNode>(MD);
    if (!Node)
      return;
    if (const auto *Scope = llvm::dyn_cast<llvm::DILexicalBlockBase>(Node);
        Scope && !hasReplayableFile(*Scope)) {
      Valid = false;
      return;
    }
    const auto *F = llvm::dyn_cast<File>(Node);
    for (auto [Index, Operand] : llvm::enumerate(Node->operands())) {
      const auto *Str = llvm::dyn_cast_or_null<MDString>(Operand.get());
      if (!Str) {
        visit(Operand.get(), Depth + 1);
        continue;
      }
      // DIFile's third operand is its checksum value. The same uniqued string
      // may also occur in arbitrary program metadata or in another DIFile
      // field. Masking it there would omit a real input to code generation.
      if (F && Index == 2 && F->getRawChecksum() &&
          F->getRawChecksum()->Value == Str && !Str->getString().empty() &&
          llvm::all_of(Str->getString(), llvm::isHexDigit))
        Checksums.insert(Str);
      else
        OtherStrings.insert(Str);
    }
  }

  // The certificate includes the closed optimizer context, which already
  // identifies every live use in order. It never reconstructs IR from the
  // bitcode, so the reader's use-list shuffles would duplicate that proof.
  llvm::ValueEnumerationHints Hints{0, false, /*HasClosedUseOrder=*/true};

public:
  void omitAsmLocations(const llvm::LLVMContext &C) {
    llvm::SmallVector<llvm::StringRef> Kinds;
    C.getMDKindNames(Kinds);
    for (auto [ID, Name] : llvm::enumerate(Kinds))
      if (Name == "srcloc")
        Hints.OmittedAsmLocation = ID;
  }

  llvm::ValueEnumerationHints enumerationHints() const { return Hints; }

  bool prepare(const llvm::Module &M) {
    unsigned Units = 0;
    for (const auto *CU : M.debug_compile_units()) {
      if (++Units != 1 || !CU->getFile() ||
          CU->getEmissionKind() != llvm::DICompileUnit::LineTablesOnly)
        return false;
      CompilationDirectory = CU->getFile()->getDirectory();
    }
    if (Units != 1)
      return false;

    llvm::SmallVector<std::pair<unsigned, llvm::MDNode *>> Attachments;
    auto VisitAttachments = [&](const auto &V) {
      if (!V.hasMetadata())
        return;
      Attachments.clear();
      V.getAllMetadata(Attachments);
      for (auto [Kind, Node] : Attachments)
        visit(Node);
    };
    for (const auto &N : M.named_metadata())
      for (const auto *MD : N.operands())
        visit(MD);
    for (const auto &G : M.globals())
      VisitAttachments(G);
    for (const auto &IFunc : M.ifuncs())
      VisitAttachments(IFunc);
    for (const auto &F : M) {
      VisitAttachments(F);
      for (const auto &BB : F) {
        if (const_cast<llvm::BasicBlock &>(BB).getTrailingDbgRecords())
          return false;
        for (const auto &I : BB) {
          if (I.hasDbgRecords() || llvm::isa<llvm::DbgInfoIntrinsic>(I))
            return false;
          ++Hints.InstructionCount;
          if (I.hasMetadataOtherThanDebugLoc())
            VisitAttachments(I);
          else if (I.getDebugLoc())
            visit(I.getDebugLoc().get());
          for (const auto &Op : I.operands()) {
            auto *MV = llvm::dyn_cast_or_null<llvm::MetadataAsValue>(Op.get());
            if (!MV)
              continue;
            Hints.MayHaveMetadataOperands = true;
            if (auto *S = llvm::dyn_cast<MDString>(MV->getMetadata()))
              OtherStrings.insert(S);
            else
              visit(MV->getMetadata());
          }
        }
      }
    }
    LineRanks.reserve(Visited.size() / 4);
    return Valid;
  }

  // A lexical block's opening brace is not a line-program location, but
  // DILocation::getMergedLocation can select it when merging locations
  // across files. Refuse every ancestor of a file transition or wrapper.
  // A sibling scope can also be matched by coordinate: require an opening
  // position distinct from every other lexical block and instruction.
  void findProjectableColumns() {
    using namespace llvm;
    DenseMap<uint64_t, const DILexicalBlock *> Positions;
    DenseSet<const DILexicalBlock *> Excluded;
    auto Record = [&](unsigned Line, unsigned Column,
                      const DILexicalBlock *Block) {
      if (Line && Column) {
        auto [It, Inserted] =
            Positions.try_emplace((uint64_t(Line) << 16) | Column, Block);
        if (!Inserted)
          It->second = nullptr;
      }
    };
    for (const auto *MD : Visited) {
      if (const auto *Loc = dyn_cast<DILocation>(MD))
        Record(Loc->getLine(), Loc->getColumn(), nullptr);
      auto *Scope = dyn_cast<DILexicalBlockBase>(MD);
      if (!Scope)
        continue;
      auto *Block = dyn_cast<DILexicalBlock>(Scope);
      if (Block)
        Record(Block->getLine(), Block->getColumn(), Block);
      if (Block && Block->getFile() &&
          Block->getFile() == Block->getScope()->getFile())
        continue;
      // The incoming edge itself can observe a coordinate in the parent.
      for (unsigned Depth = 0; Scope; ++Depth) {
        if (Depth > 128)
          return;
        if (auto *B = dyn_cast<DILexicalBlock>(Scope))
          Excluded.insert(B);
        Scope = dyn_cast<DILexicalBlockBase>(Scope->getScope());
      }
    }
    for (auto [Position, Block] : Positions)
      if (Block && Block->isDistinct() && !Excluded.contains(Block))
        ProjectedColumns.insert(Block);
  }

  unsigned lexicalColumn(const llvm::DILexicalBlock *Block) const {
    // Columns are 16 bit values. Use an out-of-domain marker so a block
    // previously eligible for projection never aliases an exact record.
    return ProjectedColumns.contains(Block) ? 1u << 16 : Block->getColumn();
  }

  uint32_t file(const File *F) {
    if (!F || Files.size() >= UINT32_MAX) {
      Valid = false;
      return 0;
    }
    auto [It, Inserted] = FileIds.try_emplace(F, Files.size());
    if (Inserted) {
      Files.push_back(F);
      NextRank.push_back(1);
    }
    return It->second;
  }

  uint32_t line(const File *F, uint32_t Line) {
    uint32_t ID = file(F);
    if (!Valid || !Line)
      return 0;
    if (Lines.size() >= UINT32_MAX || NextRank[ID] == UINT32_MAX) {
      Valid = false;
      return 0;
    }
    auto [It, Inserted] =
        LineRanks.try_emplace((uint64_t(ID) << 32) | Line, NextRank[ID]);
    if (Inserted) {
      ++NextRank[ID];
      Lines.emplace_back(ID, Line);
    }
    return It->second;
  }

  bool isChecksumOnly(const MDString *Str) const {
    return Checksums.contains(Str) && !OtherStrings.contains(Str);
  }

  bool mask(const MDString *Str) {
    bool Mask = isChecksumOnly(Str);
    MaskedStrings.push_back(Mask);
    return Mask;
  }

  // A function-block record with code zero marks the position of each tuple.
  // The record type, abbreviation and all values stay in their original order.
  void appendRecord(unsigned Code, unsigned Abbrev, llvm::ArrayRef<unsigned> V) {
    Records.push_back(Code);
    Records.push_back(Abbrev);
    Records.push_back(V.size());
    Records.append(V.begin(), V.end());
    if (Records.size() >= 4096)
      flushRecords();
  }

  bool write(llvm::StringRef Bitcode, llvm::StringRef ModuleIdentifier,
             llvm::raw_ostream &Out) {
    if (!Valid)
      return false;
    llvm::BLAKE3 Hash;
    Hash.update(llvm::arrayRefFromStringRef("ohm-line-record-certificate-v1"));
    auto HashField = [&](llvm::ArrayRef<uint8_t> Bytes) {
      uint64_t Size = Bytes.size();
      std::array<uint8_t, 8> Length;
      for (unsigned I = 0; I < 8; ++I)
        Length[I] = Size >> (8 * I);
      Hash.update(Length);
      Hash.update(Bytes);
    };
    HashField(llvm::arrayRefFromStringRef(Bitcode));
    HashField(MaskedStrings);
    flushRecords();
    HashField(RecordHash.final());
    // Bitcode readers assign the identifier, and native emitters can use it.
    HashField(llvm::arrayRefFromStringRef(ModuleIdentifier));
    auto Digest = Hash.final();

    // The consumer caps a proof at 128 MiB before decoding it. Encode into a
    // private buffer so an oversized or unsupported input leaves Out untouched.
    llvm::SmallString<0> Bytes;
    llvm::raw_svector_ostream OS(Bytes);
    auto Word = [&](uint32_t N) {
      for (unsigned I = 0; I < 32; I += 8)
        OS << char(N >> I);
    };
    auto String = [&](llvm::StringRef S) {
      if (S.size() > UINT32_MAX || S.contains('\0'))
        return false;
      Word(S.size());
      OS << S;
      return true;
    };
    if (!String(CompilationDirectory))
      return false;
    OS.write(reinterpret_cast<const char *>(Digest.data()), Digest.size());
    Word(Files.size());
    for (const auto *F : Files) {
      llvm::SmallString<256> Path;
      if (!llvm::sys::path::is_absolute(F->getFilename()))
        Path = F->getDirectory();
      llvm::sys::path::append(Path, F->getFilename());
      auto Digest = F->getChecksum();
      if (!String(Path) || !String(Digest ? Digest->Value : llvm::StringRef()))
        return false;
    }
    Word(Lines.size());
    for (auto [F, N] : Lines) {
      Word(F);
      Word(N);
    }
    if (Bytes.size() > 128 * 1024 * 1024)
      return false;
    Out << Bytes;
    return true;
  }
};
} // namespace
#endif
