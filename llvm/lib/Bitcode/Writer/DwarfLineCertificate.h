//===- DwarfLineCertificate.h - Normalize source locations for bitcode ----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_BITCODE_WRITER_DWARFLINECERTIFICATE_H
#define LLVM_LIB_BITCODE_WRITER_DWARFLINECERTIFICATE_H

#include "OhmCallerLocationProof.h"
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
  const llvm::Function *Helper = nullptr;
  const llvm::DISubprogram *HelperSP = nullptr;
  llvm::DenseSet<const llvm::DILexicalBlock *> ProjectedColumns;

  llvm::DenseSet<const llvm::DILexicalBlock *> CheckedColumns;
  llvm::SmallVector<unsigned, 0> Columns;
  llvm::DebugObjectSourceMap CallerMap;
  llvm::DenseMap<const Metadata *, unsigned> ProjectedCalls;
  llvm::SmallVector<std::array<unsigned, 5>, 0> Transfers;
  llvm::SmallVector<std::array<unsigned, 4>, 0> Callers;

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
      // The display and linkage names must occur nowhere else, even
      // as a different operand on the same distinct subprogram.
      if (Node == HelperSP && (Index == 2 || Index == 3))
        continue;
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

  bool isHelper(const llvm::Function &F) const { return &F == Helper; }

  bool prepare(const llvm::Module &M, const llvm::Function *Local = nullptr) {
    if (Local) {
      Helper = Local;
      HelperSP = Local->getSubprogram();
      if (Local->getParent() != &M || !Local->hasInternalLinkage() ||
          !HelperSP || !HelperSP->isDistinct() || !HelperSP->getRawName() ||
          HelperSP->getLinkageName() != Local->getName() ||
          HelperSP->getName() == HelperSP->getLinkageName())
        return false;
    }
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
      if (Helper && &F != Helper && F.getSubprogram() == HelperSP)
        return false;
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
    if (HelperSP) {
      for (auto *Name : {HelperSP->getRawName(), HelperSP->getRawLinkageName()})
        if (OtherStrings.contains(Name) || Checksums.contains(Name))
          return false;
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
    using Position = std::pair<const DIFile *, uint64_t>;
    DenseMap<Position, const DILexicalBlock *> Positions;
    DenseSet<uint64_t> Seen, Duplicate;
    DenseSet<const DILexicalBlock *> Excluded;
    auto Record = [&](auto *Node, const DILexicalBlock *Block) {
      if (Node->getLine() && Node->getColumn()) {
        uint64_t Key = (uint64_t(Node->getLine()) << 16) | Node->getColumn();
        if (!Seen.insert(Key).second)
          Duplicate.insert(Key);
        auto [It, Inserted] =
            Positions.try_emplace(Position{Node->getFile(), Key}, Block);
        if (!Inserted)
          It->second = nullptr;
      }
    };
    for (const auto *MD : Visited) {
      if (const auto *Loc = dyn_cast<DILocation>(MD))
        Record(Loc, nullptr);
      auto *Scope = dyn_cast<DILexicalBlockBase>(MD);
      if (!Scope)
        continue;
      auto *Block = dyn_cast<DILexicalBlock>(Scope);
      if (Block)
        Record(Block, Block);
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
    // Line ranks and the file operand preserve same-file equalities. Keep
    // same-file collisions exact in the key. A different file can move onto
    // this line or off it without changing the opening brace. Preserve its
    // column in the proof even in that case, and forbid changing it if either
    // side has any collision. The transfer path still needs global uniqueness.
    for (auto [Pos, Block] : Positions) {
      if (Block && Block->isDistinct() && !Excluded.contains(Block)) {
        CheckedColumns.insert(Block);
        if (!Duplicate.contains(Pos.second))
          ProjectedColumns.insert(Block);
      }
    }
  }

  // A split may change the source line equality at the end of the
  // expression. Require a straight-line test of the returned value with
  // the branch itself attributed to a separate, unchanged position.
  static bool
  returnsToTest(const llvm::CallInst *Call, const llvm::LoadInst *Read,
                llvm::SmallPtrSetImpl<const llvm::Instruction *> &Uses) {
    using namespace llvm;
    if (!Call->getCalledFunction() ||
        !Call->getCalledFunction()->isDeclaration() || !Read->isSimple() ||
        !Read->getType()->isIntegerTy())
      return false;
    auto *Branch = dyn_cast<CondBrInst>(Call->getParent()->getTerminator());
    auto *A = Call->getDebugLoc().get();
    auto *B = Read->getDebugLoc().get();
    if (!Branch || !Branch->getDebugLoc())
      return false;
    auto *End = Branch->getDebugLoc().get();
    if (End == A || End == B || End->getScope() != A->getScope() ||
        End->getInlinedAt() || !End->getColumn() || !End->getLine())
      return false;
    SmallVector<const Instruction *> Chain;
    bool Compared = false;
    for (const Instruction *I = Read; I != Branch; I = I->getNextNode()) {
      if (!I || !I->hasOneUse() || *I->user_begin() != I->getNextNode() ||
          (I->getDebugLoc().get() != B && I->getDebugLoc().get() != End))
        return false;
      if (auto *Cmp = dyn_cast<ICmpInst>(I)) {
        if (Compared || !isa<ConstantInt>(Cmp->getOperand(1)))
          return false;
        Compared = true;
      } else if (auto *Select = dyn_cast<SelectInst>(I)) {
        if (!isa<ConstantInt>(Select->getTrueValue()) ||
            !isa<ConstantInt>(Select->getFalseValue()))
          return false;
      } else if (I != Read && !isa<TruncInst>(I))
        return false;
      Chain.push_back(I);
    }
    if (!Compared)
      return false;
    Uses.insert(Chain.begin(), Chain.end());
    Uses.insert(Call);
    if (auto *Life = dyn_cast_or_null<IntrinsicInst>(Call->getPrevNode()))
      if (Life->getIntrinsicID() == Intrinsic::lifetime_start &&
          Life->getArgOperand(0) == Read->getPointerOperand())
        Uses.insert(Life);
    return true;
  }

  // For a direct call with a hidden data argument and an aggregate
  // result, moving the expression to a continuation line may move both
  // the call and the following read. Keep their identities and relative
  // columns. A later native check must witness the exact row transition.
  llvm::DebugObjectSourceMap *prepareDataCalls(
      const llvm::Module &M,
      llvm::function_ref<llvm::StringRef(const llvm::GlobalObject &)> Name) {
    using namespace llvm;
    if (!M.getTargetTriple().isX86() || !M.getTargetTriple().isOSLinux() ||
        !M.getDataLayout().isLittleEndian() ||
        M.getDataLayout().getPointerSizeInBits() != 64)
      return nullptr;
    // A separate scope with the same position could make a merged row
    // indistinguishable from the expression. Reject reused coordinates,
    // inlined-at anchors and subprograms with independent key statements.
    DenseMap<uint64_t, unsigned> Positions;
    auto Key = [](auto *N) {
      return (uint64_t(N->getLine()) << 16) | N->getColumn();
    };
    for (auto *MD : Visited) {
      if (auto *SP = dyn_cast<DISubprogram>(MD);
          SP && SP->getKeyInstructionsEnabled())
        return nullptr;
      if (auto *B = dyn_cast<DILexicalBlock>(MD))
        ++Positions[Key(B)];
      if (auto *L = dyn_cast<DILocation>(MD)) {
        ++Positions[Key(L)];
        if (L->getInlinedAt())
          ++Positions[Key(L->getInlinedAt())];
      }
    }
    // Validate ownership and observed instructions before committing any
    // line ranks, bitcode records or substituted constant data. An ineligible
    // module may still use the exact caller records and import projection.
    struct Expression {
      const DILocation *Call, *Read;
      const DILexicalBlock *Block;
    };
    SmallVector<Expression, 4> Expressions;
    DenseSet<const Metadata *> Proposed;
    SmallPtrSet<const Instruction *, 32> Uses;
    StringMap<const File *> Sources;
    for (const auto &G : M.globals()) {
      if (Name(G) == G.getName())
        continue;
      for (const Use &U : G.uses()) {
        auto *Call = dyn_cast<CallInst>(U.getUser());
        if (!Call || !Call->getDebugLoc() || Call->arg_empty() ||
            !Call->paramHasAttr(0, Attribute::StructRet))
          continue;
        auto *Read = dyn_cast_or_null<LoadInst>(Call->getNextNode());
        if (!Read || Read->getPointerOperand() != Call->getArgOperand(0))
          continue;
        const DILocation *A = Call->getDebugLoc(), *B = Read->getDebugLoc();
        auto *Block = dyn_cast<DILexicalBlock>(A->getScope());
        if (!B || !Block || !ProjectedColumns.contains(Block) ||
            A->getInlinedAt() || B->getInlinedAt() || A->isImplicitCode() ||
            B->isImplicitCode() || A->getAtomGroup() || B->getAtomGroup() ||
            Positions.lookup(Key(A)) != 1 || Positions.lookup(Key(B)) != 1 ||
            A->getScope() != B->getScope() || A->getLine() != B->getLine() ||
            A->getColumn() <= B->getColumn() || A->getColumn() > 127 ||
            !B->getColumn() || !A->getLine() ||
            (Block->getLine() != A->getLine() &&
             Block->getLine() != A->getLine() + 1) ||
            Proposed.contains(Block))
          continue;
        const File *F = A->getFile();
        if (!F || F->getDirectory() != CompilationDirectory ||
            !F->getChecksum() || F->getFilename().empty() ||
            sys::path::is_absolute(F->getFilename()) ||
            !returnsToTest(Call, Read, Uses))
          continue;
        Proposed.insert(A);
        Proposed.insert(B);
        Proposed.insert(Block);
        Expressions.push_back({A, B, Block});
        Sources.try_emplace(F->getFilename(), F);
      }
    }
    if (Sources.empty())
      return nullptr;
    for (auto &F : M)
      for (auto &BB : F)
        for (auto &I : BB)
          if (I.getDebugLoc() && Proposed.contains(I.getDebugLoc().get()) &&
              !Uses.contains(&I))
            return nullptr;
    struct Location {
      const GlobalVariable *Global;
      const ConstantDataArray *Tail;
      const File *Source;
      unsigned Index, Line, Column;
      bool Unused;
    };
    SmallVector<Location, 0> Locations;
    DenseSet<const ConstantDataArray *> Tails;
    DenseSet<const GlobalVariable *> Owners;
    SmallPtrSet<const GlobalVariable *, 4> Paths;
    for (auto [Index, G] : enumerate(M.globals())) {
      auto R = ohm_location::readRecord(G);
      if (!R || !R->HasColumn || !G.getInitializer()->hasOneUse() ||
          G.getInitializer()->isUsedByMetadata())
        continue;
      auto *F = Sources.lookup(R->Path);
      if (!F)
        continue;
      if (!all_of(G.uses(), [](const Use &U) {
            auto *C = dyn_cast<CallBase>(U.getUser());
            return C && C->getCalledFunction() &&
                   C->getFunctionType() ==
                       C->getCalledFunction()->getFunctionType();
          }))
        continue;
      bool Unused = false;
      if (!ohm_location::addressOnly(G)) {
        if (G.use_empty() || !all_of(G.uses(), [](const Use &U) {
              const Function *Callee = nullptr;
              unsigned I;
              return ohm_location::passedToCallee(U, Callee, I) &&
                     Callee->hasLocalLinkage() && !Callee->isDeclaration() &&
                     Callee->getArg(I)->use_empty() &&
                     !Callee->getArg(I)->isUsedByMetadata();
            }))
          continue;
        Unused = true;
      }
      std::string Tail = R->Tail->getAsString().str();
      unsigned Line = support::endian::read32le(Tail.data() + 8);
      unsigned Column = support::endian::read32le(Tail.data() + 12);
      if (!Line || !Column)
        continue;
      Paths.insert(R->File);
      Owners.insert(&G);
      if (!Tails.insert(R->Tail).second)
        return nullptr;
      Locations.push_back(
          {&G, R->Tail, F, unsigned(Index), Line, Column, Unused});
    }
    // The anonymous .Lanon suffix is assigned after optimization. Prove
    // exclusive ownership of each filename before matching its sections by
    // value. A GEP, alias, alternative layout or unproved user rules it out.
    for (auto *Path : Paths) {
      for (auto *User : Path->users()) {
        auto *Init = dyn_cast<ConstantStruct>(User);
        if (!Init || !Init->hasOneUse() ||
            !Owners.contains(dyn_cast<GlobalVariable>(*Init->user_begin())))
          return nullptr;
      }
      StringRef Bytes =
          cast<ConstantDataArray>(Path->getInitializer())->getAsString();
      for (const auto &G : M.globals())
        if (&G != Path && G.hasInitializer())
          if (auto *C = dyn_cast<ConstantDataSequential>(G.getInitializer()))
            if (C->getRawDataValues().contains(Bytes))
              return nullptr;
    }
    for (auto [A, B, Block] : Expressions) {
      unsigned Index = 3 * Transfers.size();
      unsigned F = file(A->getFile());
      ProjectedCalls[A] = Index;
      ProjectedCalls[B] = Index + 1;
      ProjectedCalls[Block] = Index + 2;
      Transfers.push_back(
          {F, A->getLine(), A->getColumn(), B->getColumn(), Block->getLine()});
      appendRecord(0, 1, {F, A->getColumn() - B->getColumn()});
    }
    for (auto [G, Data, F, Index, Line, Column, Unused] : Locations) {
      unsigned Rank = line(F, Line);
      appendRecord(0, 2, {Index, file(F), Rank, Column, Unused});
      std::string Tail = Data->getAsString().str();
      support::endian::write32le(Tail.data() + 8, Rank);
      CallerMap.CallerTails.try_emplace(Data, std::move(Tail));
      CallerMap.CallerInitializers.insert(G->getInitializer());
      Callers.push_back({file(F), Line, Column, Unused});
    }
    return Locations.empty() ? nullptr : &CallerMap;
  }

  template <typename Node> unsigned expressionLine(const Node *N) {
    auto I = ProjectedCalls.find(N);
    return I == ProjectedCalls.end() ? line(N->getFile(), N->getLine())
                                     : UINT32_MAX - I->second;
  }

  unsigned expressionColumn(const llvm::DILocation *N) {
    return ProjectedCalls.contains(N) ? 0 : N->getColumn();
  }

  unsigned lexicalColumn(const llvm::DILexicalBlock *Block) {
    if (!CheckedColumns.contains(Block))
      return Block->getColumn();
    // Bind each proof word to the corresponding lexical record in bitcode
    // order. The marker is outside the 16-bit domain of actual columns.
    Columns.push_back(Block->getColumn() |
                      (unsigned(ProjectedColumns.contains(Block)) << 16));
    return 1u << 16;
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
    unsigned Mask = isChecksumOnly(Str);
    if (HelperSP) {
      if (Str == HelperSP->getRawName())
        Mask = 2;
      else if (Str == HelperSP->getRawLinkageName())
        Mask = 3;
    }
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
    if (!Valid || !CallerMap.Valid)
      return false;
    llvm::BLAKE3 Hash;
    llvm::StringRef Version = Columns.empty()
                                  ? "ohm-line-record-certificate-v1"
                                  : "ohm-line-record-certificate-columns-v2";
    if (Helper)
      Version = "ohm-line-record-certificate-helper-v1";
    Hash.update(llvm::arrayRefFromStringRef(Version));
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
    if (!Transfers.empty() || !Columns.empty()) {
      Word(Transfers.size());
      for (auto Transfer : Transfers)
        for (auto V : Transfer)
          Word(V);
      Word(Callers.size());
      for (auto Caller : Callers)
        for (auto V : Caller)
          Word(V);
      if (!Columns.empty()) {
        Word(Columns.size());
        for (unsigned Column : Columns)
          Word(Column);
      }
    }
    if (Bytes.size() > 128 * 1024 * 1024)
      return false;
    Out << Bytes;
    return true;
  }
};
} // namespace
#endif
