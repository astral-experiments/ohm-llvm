//===- OhmTraitImports.cpp - Relocatable Rust method imports -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "OhmTraitImports.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/StringTableBuilder.h"
#include "llvm/Object/ELFTypes.h"

#include "llvm/DebugInfo/DWARF/OhmDwarfRebase.h"
#include "llvm/Support/raw_ostream.h"
using namespace llvm;
namespace {
// The closed DWARF line certificate starts with the compilation directory
// and a digest of the ordered IR, optimizer context and relative positions.
// The remaining fields record the exact checksums and source coordinates.
struct CertificateReader {
  StringRef Bytes;

  bool word(uint32_t &Value) {
    if (Bytes.size() < 4)
      return false;
    Value = support::endian::read32le(Bytes.data());
    Bytes = Bytes.drop_front(4);
    return true;
  }

  bool field(StringRef &Value) {
    uint32_t Size;
    if (!word(Size) || Size > Bytes.size())
      return false;
    Value = Bytes.take_front(Size);
    Bytes = Bytes.drop_front(Size);
    return true;
  }

  bool header(StringRef &Directory, StringRef &Digest) {
    if (!field(Directory) || Bytes.size() < 32)
      return false;
    Digest = Bytes.take_front(32);
    Bytes = Bytes.drop_front(32);
    return true;
  }
};

bool canonicalPath(StringRef Path) {
  if (!Path.starts_with("/") || Path.ends_with("/") || Path.contains("//"))
    return false;
  for (StringRef Part : split(Path, '/'))
    if (Part == "." || Part == "..")
      return false;
  return true;
}

// Mirror rustc's dwarf_certificate::compare. Require an unambiguous,
// monotone line mapping for each changed file. Unchanged files must preserve
// every coordinate. Rebase only after validating the complete certificate.
bool compareLines(StringRef Previous, StringRef Current, ohm::SourceMap &Map) {
  CertificateReader Old{Previous}, New{Current};
  StringRef OldDir, NewDir, OldDigest, NewDigest;
  if (!Old.header(OldDir, OldDigest) || !New.header(NewDir, NewDigest) ||
      OldDir != NewDir || OldDigest != NewDigest || NewDir.contains('\0'))
    return false;
  uint32_t Count, NewCount;
  if (!Old.word(Count) || !New.word(NewCount) || Count != NewCount ||
      Count > Old.Bytes.size() / 8 || Count > New.Bytes.size() / 8)
    return false;
  SmallVector<std::string> Paths;
  StringMap<std::pair<StringRef, StringRef>> Checksums;
  for (size_t I = 0; I < Count; ++I) {
    StringRef Path, NewPath, Before, After;
    if (!Old.field(Path) || !New.field(NewPath) || Path != NewPath ||
        Path.contains('\0') || !Old.field(Before) || !New.field(After))
      return false;
    Paths.push_back(Path.starts_with("/") ? Path.str()
                                          : (NewDir + "/" + Path).str());
    auto Pair = std::make_pair(Before, After);
    if (Checksums.try_emplace(Paths.back(), Pair).first->second != Pair)
      return false;
    if (Before != After) {
      if (Before.empty() || After.empty() || !canonicalPath(Paths.back()))
        return false;
      Map.try_emplace(Paths.back());
    }
  }
  if (!Old.word(Count) || !New.word(NewCount) || Count != NewCount ||
      Old.Bytes.size() != uint64_t(Count) * 8 ||
      Old.Bytes.size() != New.Bytes.size())
    return false;
  for (size_t I = 0; I < Count; ++I) {
    uint32_t File, NewFile, From, To;
    if (!Old.word(File) || !New.word(NewFile) || File != NewFile ||
        File >= Paths.size() || !Old.word(From) || !New.word(To) || !From ||
        !To)
      return false;
    auto It = Map.find(Paths[File]);
    if (It == Map.end()) {
      if (From != To)
        return false;
    } else if (It->second.try_emplace(From, To).first->second != To)
      return false;
  }
  for (const auto &File : Map) {
    uint32_t Last = 0;
    for (auto Line : File.second) {
      if (Line.second <= Last)
        return false;
      Last = Line.second;
    }
  }
  return true;
}
} // namespace

static bool consumeIdentifier(StringRef &S) {
  uint64_t Size;
  if (S.starts_with("0") || S.consumeInteger(10, Size) || !Size ||
      Size > S.size() || !isAlpha(S.front()))
    return false;
  if (!all_of(S.take_front(Size),
              [](char C) { return isAlnum(C) || C == '_'; }))
    return false;
  S = S.drop_front(Size);
  return true;
}

static bool consumeCrate(StringRef &S) {
  if (!S.consume_front("Cs"))
    return false;
  S = S.drop_while(isAlnum);
  return S.consume_front("_") && consumeIdentifier(S);
}

static bool consumeTypePath(StringRef &S) {
  size_t Segments = 0;
  while (S.consume_front("Nt"))
    ++Segments;
  if (!Segments || !consumeCrate(S))
    return false;
  while (Segments--)
    if (!consumeIdentifier(S))
      return false;
  return true;
}

// Restrict to the v0 path of a provided trait method with a nominal receiver
// and a nominal trait: Nv Y <receiver> <trait> <method>. Accept a trailing
// instantiating crate only after parsing both complete type paths and the
// method. Generics, backreferences and special identifiers are out of scope.
static StringRef traitImportMethodPath(StringRef Name) {
  StringRef Rest = Name;
  if (!Rest.consume_front("_RNvY") || !consumeTypePath(Rest) ||
      !consumeTypePath(Rest) || !consumeIdentifier(Rest))
    return {};
  StringRef Path = Name.drop_back(Rest.size());
  return consumeCrate(Rest) && Rest.empty() ? Path : StringRef();
}

// For an inherent method defined beside its nominal receiver, v0 can
// encode Nv M s<ordinal>_ <module> Nt B<offset>_ <receiver> <method>.
// An earlier impl can change both the ordinal and the backreference to
// the module. Project the name as if it had no ordinal, after checking
// the backreference resolves to precisely that module.
static StringRef methodPath(StringRef Name, SmallVectorImpl<char> &Storage) {
  StringRef Rest = Name;
  if (!Rest.consume_front("_RNvMs"))
    return traitImportMethodPath(Name);

  StringRef Ordinal = Rest.take_while(isAlnum);
  // Accept only explicit ordinals with at most ten base-62 digits.
  if (Ordinal.size() > 10 || (Ordinal.size() > 1 && Ordinal.front() == '0'))
    return {};
  Rest = Rest.drop_front(Ordinal.size());
  if (!Rest.consume_front("_"))
    return {};
  StringRef ModulePath = Rest;
  size_t Offset = Name.size() - Rest.size() - 2;
  if (!consumeTypePath(Rest))
    return {};
  ModulePath = ModulePath.drop_back(Rest.size());

  // Offsets are relative to the end of "_R". Here Offset is 5 to 15,
  // so (Offset - 1) fits in one digit. Without an ordinal it becomes 2.
  constexpr StringLiteral Digits("0123456789abcdef");
  if (!Rest.consume_front("NtB") || Rest.size() < 2 ||
      Rest[0] != Digits[Offset - 1] || Rest[1] != '_')
    return {};
  Rest = Rest.drop_front(2);
  StringRef ReceiverAndMethod = Rest;
  if (!consumeIdentifier(Rest) || !consumeIdentifier(Rest) || !Rest.empty())
    return {};

  raw_svector_ostream(Storage)
      << "_RNvM" << ModulePath << "NtB2_" << ReceiverAndMethod;
  return StringRef(Storage.data(), Storage.size());
}

// Nominal v0 data symbol with a non-generic module path. The leaf is an
// ordinary upper-case Rust static identifier. Keep the module path exact.
static StringRef staticImportPath(StringRef Name) {
  StringRef Rest = Name;
  if (!Rest.consume_front("_RNv") || !consumeTypePath(Rest))
    return {};
  StringRef Path = Name.drop_back(Rest.size());
  if (!all_of(Rest, [](char C) {
        return isDigit(C) || (C >= 'A' && C <= 'Z') || C == '_';
      }) ||
      !consumeIdentifier(Rest) || !Rest.empty())
    return {};
  return Path;
}

static bool directDataImport(const GlobalVariable &G) {
  if (!G.isDeclaration() || !G.hasExternalLinkage() ||
      !G.hasHiddenVisibility() || G.getAddressSpace() || G.hasComdat() ||
      G.hasSection() || G.isThreadLocal() || G.isUsedByMetadata() ||
      G.hasMetadata() || G.use_empty())
    return false;
  return all_of(G.uses(), [](const Use &U) {
    auto *CB = dyn_cast<CallBase>(U.getUser());
    if (!CB || !CB->isArgOperand(&U) || CB->hasOperandBundles() ||
        (!isa<CallInst>(CB) && !isa<InvokeInst>(CB)))
      return false;
    const auto *Callee = CB->getCalledFunction();
    return Callee && !Callee->isIntrinsic() && !Callee->isVarArg() &&
           Callee->getFunctionType() == CB->getFunctionType() &&
           CB->paramHasAttr(CB->getArgOperandNo(&U), Attribute::ReadOnly);
  });
}

static bool sameMethodPath(StringRef Old, StringRef Current) {
  if (StringRef Path = staticImportPath(Old); !Path.empty())
    return Path == staticImportPath(Current);
  SmallString<128> A, B;
  StringRef Path = methodPath(Old, A);
  return !Path.empty() && Path == methodPath(Current, B);
}

// All uses of this arbitrary external function must be direct callee
// operands. Its linkage, ABI, arguments, attributes and call sites remain
// part of the closed signature. No function bodies or debug names are masked.
static bool isDirectImport(const Function &F) {
  if (!F.isDeclaration() || !F.hasExternalLinkage() || F.hasComdat() ||
      F.hasSection() || F.isVarArg() || F.isUsedByMetadata() ||
      F.hasMetadata() || F.use_empty())
    return false;
  return all_of(F.uses(), [](const Use &U) {
    auto *CB = dyn_cast<CallBase>(U.getUser());
    return CB && CB->isCallee(&U);
  });
}

bool ohm::isRegisterBarrier(const CallBase &CB) {
  // 'r' selects a general-purpose register. The 'q' modifier prints its
  // 64-bit name inside a fixed comment. No symbol spelling or assembler
  // directive can enter the template through this substitution.
  const auto *Asm = dyn_cast<InlineAsm>(CB.getCalledOperand());
  return Asm && CB.getModule()->getTargetTriple().getArch() == Triple::x86_64 &&
         isa<CallInst>(CB) && CB.getType()->isVoidTy() && CB.arg_size() == 1 &&
         CB.getArgOperand(0)->getType()->isIntegerTy(64) &&
         !CB.getFunctionType()->isVarArg() && Asm->hasSideEffects() &&
         !Asm->isAlignStack() && !Asm->canThrow() &&
         Asm->getDialect() == InlineAsm::AD_Intel &&
         Asm->getAsmString() == "/* ${0:q} */" &&
         Asm->getConstraintString() == "r,~{dirflag},~{fpsr},~{flags}";
}

bool ohm::writeTraitImportSignature(const Module &M, SmallVectorImpl<char> &Key,
                                    SmallVectorImpl<char> &Manifest,
                                    function_ref<bool(StringRef)> ShouldProbe) {
  SmallVector<char, 0> Imports;
  if (M.getDwarfVersion() != 4 || !M.getModuleInlineAsm().empty() ||
      !M.alias_empty() || !M.ifunc_empty())
    return false;

  SmallString<128> Canonical;
  DenseMap<const GlobalObject *, StringRef> Paths;
  StringSet<> Seen;
  for (const Function &F : M) {
    if (!F.isDeclaration())
      continue;
    Canonical.clear();
    StringRef Path = methodPath(F.getName(), Canonical);
    if (Path.empty() || !isDirectImport(F))
      continue;
    // The LLVM assembler-name escape is stripped before ELF emission. Its
    // references would share the import's symbol index and could not be
    // distinguished from the calls we intend to rebind.
    auto [It, Unique] = Seen.insert(Path);
    if (!Unique || M.getNamedValue(("\1" + F.getName()).str()) ||
        M.getNamedValue(Path))
      return false;
    Paths[&F] = It->getKey();
    Imports.append(F.getName().begin(), F.getName().end());
    Imports.push_back('\0');
  }
  // Keep separate external data declarations distinct even when they
  // belong to the same module. The closed bitcode binds each use to
  // its exact declaration index, including the argument attributes.
  const auto *Units = M.getNamedMetadata("llvm.dbg.cu");
  const auto *CU = Units && Units->getNumOperands() == 1
                       ? dyn_cast<DICompileUnit>(Units->getOperand(0))
                       : nullptr;
  bool Lines = CU && CU->getEmissionKind() == DICompileUnit::LineTablesOnly &&
               !CU->getDebugInfoForProfiling();
  unsigned Ordinal = 0;
  for (const GlobalVariable &G : M.globals()) {
    StringRef Path = staticImportPath(G.getName());
    if (!Lines || Path.empty() || !directDataImport(G))
      continue;
    Canonical.clear();
    raw_svector_ostream(Canonical) << Path << ".ohm.data." << Ordinal++;
    auto [It, Unique] = Seen.insert(Canonical);
    if (!Unique || M.getNamedValue(("\1" + G.getName()).str()) ||
        M.getNamedValue(Canonical))
      return false;
    Paths[&G] = It->getKey();
    Imports.append(G.getName().begin(), G.getName().end());
    Imports.push_back('\0');
  }
  StringRef Roster(Imports.data(), Imports.size());
  if (ShouldProbe ? !ShouldProbe(Roster) : Roster.empty())
    return false;

  // Assembly can reference spelling-dependent symbols outside IR use lists.
  bool HasBarrier = false;
  for (const Function &F : M)
    for (const BasicBlock &BB : F)
      for (const Instruction &I : BB)
        if (auto *CB = dyn_cast<CallBase>(&I); CB && CB->isInlineAsm()) {
          if (!isRegisterBarrier(*CB))
            return false;
          HasBarrier = true;
        }
  auto GetName = [&](const GlobalObject &F) {
    auto It = Paths.find(&F);
    return It != Paths.end() ? It->second : F.getName();
  };
  SmallVector<char, 0> Certificate;
  raw_svector_ostream Stream(Certificate);
  // Rust encodes source spans in !srcloc for inline asm diagnostics. Keep
  // the original locations on the live module, including on a cache miss.
  if (!writeProjectedDwarfImportCertificate(M, Stream, GetName, HasBarrier))
    return false;
  CertificateReader Reader{StringRef(Certificate.data(), Certificate.size())};
  StringRef Directory, Digest;
  if (!Reader.header(Directory, Digest) || Certificate.size() >= (128u << 20))
    return false;
  Key.append(Certificate.begin(), Certificate.end() - Reader.Bytes.size());
  char Size[4];
  support::endian::write32le(Size, Certificate.size());
  Manifest.append(Size, Size + 4);
  Manifest.append(Certificate.begin(), Certificate.end());
  Manifest.append(Imports.begin(), Imports.end());
  return true;
}

// The integrated assembler emits the symbol and section names into a
// single suffix-compressed string table immediately before the section
// headers. Rebuild it with the same builder, preserving section and symbol
// indices: relocations and all index-based metadata keep their targets.
static bool renameObjectImports(StringRef Object,
                                const StringMap<StringRef> &Renames,
                                SmallVectorImpl<char> &Output) {
  using Header = object::ELF64LE::Ehdr;
  using Section = object::ELF64LE::Shdr;
  using Symbol = object::ELF64LE::Sym;
  using Relocation = object::ELF64LE::Rela;
  if (Object.size() < sizeof(Header) || Object.size() > (128u << 20))
    return false;
  Header H;
  memcpy(&H, Object.data(), sizeof(H));
  if (!H.checkMagic() || H.getFileClass() != ELF::ELFCLASS64 ||
      H.getDataEncoding() != ELF::ELFDATA2LSB || H.e_type != ELF::ET_REL ||
      H.e_machine != ELF::EM_X86_64 || H.e_ehsize != sizeof(Header) ||
      H.e_flags || H.e_version != ELF::EV_CURRENT || H.e_entry || H.e_phnum ||
      H.e_phoff || H.e_shentsize != sizeof(Section) ||
      H.e_shoff >= Object.size() ||
      Object.size() - H.e_shoff != size_t(H.e_shnum) * sizeof(Section) ||
      !H.e_shstrndx || H.e_shstrndx >= H.e_shnum)
    return false;
  SmallVector<Section> Sections(H.e_shnum);
  memcpy(Sections.data(), Object.data() + H.e_shoff,
         H.e_shnum * sizeof(Section));
  auto &StrSec = Sections[H.e_shstrndx];
  if (StrSec.sh_type != ELF::SHT_STRTAB || StrSec.sh_flags ||
      StrSec.sh_offset > H.e_shoff || StrSec.sh_offset < sizeof(Header) ||
      StrSec.sh_size > H.e_shoff - StrSec.sh_offset ||
      alignTo(StrSec.sh_offset + StrSec.sh_size, 8) != H.e_shoff)
    return false;
  StringRef Table = Object.substr(StrSec.sh_offset, StrSec.sh_size);
  if (Table.empty() || Table.front() || Table.back())
    return false;
  Section *SymSec = nullptr;
  for (auto &S : Sections) {
    if (S.sh_type == ELF::SHT_REL || S.sh_type == ELF::SHT_CREL ||
        S.sh_type == ELF::SHT_DYNAMIC || S.sh_type == ELF::SHT_DYNSYM)
      return false;
    if (&S != &StrSec && S.sh_type != ELF::SHT_NOBITS &&
        (S.sh_offset > StrSec.sh_offset ||
         S.sh_size > StrSec.sh_offset - S.sh_offset))
      return false;
    if (S.sh_type == ELF::SHT_SYMTAB) {
      if (SymSec || S.sh_link != H.e_shstrndx ||
          S.sh_entsize != sizeof(Symbol) || !S.sh_size ||
          S.sh_size % sizeof(Symbol) || S.sh_offset < sizeof(Header))
        return false;
      SymSec = &S;
    } else if (S.sh_link == H.e_shstrndx)
      return false;
    if (S.sh_name >= Table.size())
      return false;
  }
  if (!SymSec)
    return false;
  for (auto &S : Sections)
    if (&S != SymSec && S.sh_type != ELF::SHT_NOBITS && S.sh_size &&
        S.sh_offset < SymSec->sh_offset + SymSec->sh_size &&
        S.sh_offset + S.sh_size > SymSec->sh_offset)
      return false;

  // Refuse producer metadata that embeds a changed name, even when it
  // carries no relocation. Allocated literal strings are part of the exact
  // IR and keep their original bytes.
  for (const Section &S : Sections) {
    if (S.sh_flags & ELF::SHF_COMPRESSED)
      return false;
    if (S.sh_type != ELF::SHT_PROGBITS || (S.sh_flags & ELF::SHF_ALLOC))
      continue;
    StringRef Data = Object.substr(S.sh_offset, S.sh_size);
    for (const auto &Pair : Renames)
      if (Data.contains(Pair.first()))
        return false;
  }

  SmallVector<Symbol> Symbols(SymSec->sh_size / sizeof(Symbol));
  memcpy(Symbols.data(), Object.data() + SymSec->sh_offset, SymSec->sh_size);
  StringSet<> Destinations, Seen;
  for (auto &Pair : Renames)
    if (!Destinations.insert(Pair.second).second)
      return false;
  StringTableBuilder Builder(StringTableBuilder::ELF);
  for (const Section &S : Sections) {
    if (!S.sh_name)
      continue;
    // A named section can supply its own implicit symbol at assembly time.
    StringRef Name(Table.data() + S.sh_name);
    if (Renames.contains(Name) || Destinations.contains(Name))
      return false;
    Builder.add(Name);
  }
  SmallVector<StringRef> Names;
  SmallDenseSet<size_t> Changed, DataImports;
  for (auto &S : Symbols) {
    if (S.st_name >= Table.size())
      return false;
    StringRef Name(Table.data() + S.st_name);
    // Keep any use of ELF version syntax for either name out of replay.
    StringRef Base = Name.split('@').first;
    if (Destinations.contains(Base) || (Base != Name && Renames.contains(Base)))
      return false;
    if (auto It = Renames.find(Name); It != Renames.end()) {
      if (S.st_shndx != ELF::SHN_UNDEF || S.st_value || S.st_size ||
          S.getBinding() != ELF::STB_GLOBAL ||
          (S.getType() != ELF::STT_FUNC && S.getType() != ELF::STT_NOTYPE) ||
          (S.st_other != ELF::STV_DEFAULT && S.st_other != ELF::STV_HIDDEN) ||
          !Seen.insert(Name).second)
        return false;
      if (!staticImportPath(Name).empty()) {
        if (S.getType() != ELF::STT_NOTYPE || S.st_other != ELF::STV_HIDDEN)
          return false;
        DataImports.insert(Names.size());
      }
      Name = It->second;
      Changed.insert(Names.size());
    }
    Names.push_back(Name);
    if (!Name.empty())
      Builder.add(Name);
  }
  if (Seen.size() != Renames.size())
    return false;
  // Every surviving reference must be an ordinary code relocation. In
  // particular refuse imports that occur as addresses in data or DWARF.
  SmallDenseSet<size_t> Referenced;
  SmallDenseSet<uint32_t> CodeTargets;
  for (const Section &Rel : Sections) {
    // A COMDAT signature can share the imported function's symbol index.
    // Rebinding it would also change how the linker selects the group.
    if (Rel.sh_type == ELF::SHT_GROUP && Changed.contains(Rel.sh_info))
      return false;
    if (Rel.sh_type != ELF::SHT_RELA)
      continue;
    if (Rel.sh_link != size_t(SymSec - Sections.data()) || !Rel.sh_info ||
        Rel.sh_info >= Sections.size() ||
        Rel.sh_entsize != sizeof(Relocation) ||
        Rel.sh_size % sizeof(Relocation))
      return false;
    const auto &Target = Sections[Rel.sh_info];
    bool CheckData = !DataImports.empty() &&
                     (Target.sh_flags & ELF::SHF_EXECINSTR);
    // LLVM emits one ordered relocation section per code section. Require
    // this before relying on the adjacent entries to rule out overlaps.
    if (CheckData && !CodeTargets.insert(Rel.sh_info).second)
      return false;
    uint64_t Previous = 0, Occupied = 0;
    for (size_t Off = 0; Off < Rel.sh_size; Off += sizeof(Relocation)) {
      Relocation R;
      memcpy(&R, Object.data() + Rel.sh_offset + Off, sizeof(R));
      auto Id = R.getSymbol(false);
      if (Id >= Symbols.size())
        return false;
      if (CheckData) {
        if ((Off && R.r_offset <= Previous) || R.r_offset < Occupied)
          return false;
        Previous = R.r_offset;
      }
      if (!Changed.contains(Id))
        continue;
      if (Target.sh_type != ELF::SHT_PROGBITS ||
          !(Target.sh_flags & ELF::SHF_EXECINSTR) || Target.sh_size < 4 ||
          R.r_offset > Target.sh_size - 4 || R.r_addend != -4)
        return false;
      if (DataImports.contains(Id)) {
        // A hidden data address is materialized with a RIP-relative
        // LEA, followed by a four-byte PC32 displacement. Refuse calls,
        // inline data, or another relocation touching the instruction.
        if (R.getType(false) != ELF::R_X86_64_PC32 || R.r_offset < 3 ||
            !(Target.sh_flags & ELF::SHF_ALLOC) ||
            (Target.sh_flags & ELF::SHF_WRITE))
          return false;
        auto *Code = reinterpret_cast<const uint8_t *>(
            Object.data() + Target.sh_offset + R.r_offset - 3);
        if ((Code[0] != 0x48 && Code[0] != 0x4c) || Code[1] != 0x8d ||
            (Code[2] & 0xc7) != 0x05 || support::endian::read32le(Code + 3))
          return false;
        if (Off) {
          Relocation Prev;
          memcpy(&Prev, Object.data() + Rel.sh_offset + Off - sizeof(Prev),
                 sizeof(Prev));
          unsigned Type = Prev.getType(false);
          uint64_t Width = Type == ELF::R_X86_64_PC32 ||
                                   Type == ELF::R_X86_64_PLT32
                               ? 4
                               : 16;
          if (R.r_offset - Prev.r_offset < 3 + Width)
            return false;
        }
        Occupied = R.r_offset + 4;
      }
      switch (R.getType(false)) {
      case ELF::R_X86_64_PLT32:
      case ELF::R_X86_64_PC32:
      case ELF::R_X86_64_GOTPCREL:
      case ELF::R_X86_64_GOTPCRELX:
      case ELF::R_X86_64_REX_GOTPCRELX:
        Referenced.insert(Id);
        break;
      default:
        return false;
      }
    }
  }
  if (Referenced.size() != Changed.size())
    return false;
  Builder.finalize();
  if (Builder.getSize() > (128u << 20))
    return false;
  for (auto &S : Sections)
    if (S.sh_name)
      S.sh_name = Builder.getOffset(Table.data() + S.sh_name);
  for (auto [S, Name] : zip_equal(Symbols, Names))
    if (S.st_name)
      S.st_name = Builder.getOffset(Name);
  StrSec.sh_size = Builder.getSize();
  H.e_shoff = alignTo(StrSec.sh_offset + StrSec.sh_size, 8);
  Output.assign(Object.begin(), Object.begin() + StrSec.sh_offset);
  Output.resize(H.e_shoff + H.e_shnum * sizeof(Section), 0);
  memcpy(Output.data(), &H, sizeof(Header));
  memcpy(Output.data() + SymSec->sh_offset, Symbols.data(), SymSec->sh_size);
  Builder.write(reinterpret_cast<uint8_t *>(Output.data() + StrSec.sh_offset));
  memcpy(Output.data() + H.e_shoff, Sections.data(),
         H.e_shnum * sizeof(Section));
  return true;
}

bool ohm::rebindTraitImports(StringRef Object, StringRef Old, StringRef Current,
                             SmallVectorImpl<char> &Output) {
  StringRef BeforeLines, AfterLines;
  CertificateReader Previous{Old}, Next{Current};
  if (!Previous.field(BeforeLines) || !Next.field(AfterLines) ||
      BeforeLines.empty() || AfterLines.empty())
    return false;
  Old = Previous.Bytes;
  Current = Next.Bytes;
  if ((!Old.empty() && Old.back()) || (!Current.empty() && Current.back()))
    return false;
  StringMap<StringRef> Renames;
  while (!Old.empty() && !Current.empty()) {
    auto [Before, OldTail] = Old.split('\0');
    auto [After, NewTail] = Current.split('\0');
    if (Before.empty() || After.empty())
      return false;
    if (Before != After && (!sameMethodPath(Before, After) ||
                            !Renames.try_emplace(Before, After).second))
      return false;
    Old = OldTail;
    Current = NewTail;
  }
  if (!Old.empty() || !Current.empty())
    return false;
  if (BeforeLines == AfterLines)
    return !Renames.empty() && renameObjectImports(Object, Renames, Output);
  SourceMap Map;
  if (!compareLines(BeforeLines, AfterLines, Map))
    return false;
  auto Rebased =
      rebaseDwarf4(MemoryBufferRef(Object, "cached trait donor"), Map);
  if (!Rebased) {
    consumeError(Rebased.takeError());
    return false;
  }
  if (Renames.empty()) {
    Output.assign(Rebased->Bytes.begin(), Rebased->Bytes.end());
    return true;
  }
  return renameObjectImports(
      StringRef(Rebased->Bytes.data(), Rebased->Bytes.size()), Renames, Output);
}

// A shared monomorphization can move between crates after an edit, even
// when the call and its concrete type stay the same. Accept the v0 path
// of a free function with a single argument T<U>, where T and U are both
// nominal paths. Keep that entire path in the key and put only the final
// instantiating crate in the binding. Reject additional types or suffixes.
static StringRef genericProviderPath(StringRef Name) {
  StringRef S = Name;
  if (!S.consume_front("_RINv") || !consumeTypePath(S) ||
      !consumeIdentifier(S) || !S.consume_front("I") ||
      !consumeTypePath(S) || !consumeTypePath(S) || !S.consume_front("EE"))
    return {};
  StringRef Path = Name.drop_back(S.size());
  return consumeCrate(S) && S.empty() ? Path : StringRef();
}

// A monomorphic receiver and trait, with a single nominal method type
// argument. Both the receiver's module and the instantiating crate must
// refer to the same local path. Erase only the impl ordinal and the two
// offsets that depend on its encoded length.
static StringRef genericImportPath(StringRef Name, SmallVectorImpl<char> &Out) {
  StringRef S = Name;
  if (!S.consume_front("_RINvXs"))
    return genericProviderPath(Name);
  StringRef Ordinal = S.take_while(isAlnum);
  if (Ordinal.size() > 10 || (Ordinal.size() > 1 && Ordinal.front() == '0'))
    return {};
  S = S.drop_front(Ordinal.size());
  if (!S.consume_front("_"))
    return {};
  StringRef Module = S;
  // Offsets are relative to the end of "_R". The module begins at
  // 6..16 and its crate begins two bytes later, after "Nt".
  unsigned Offset = Name.size() - S.size() - 2;
  if (!S.consume_front("Nt") || !consumeCrate(S) || !consumeIdentifier(S))
    return {};
  Module = Module.drop_back(S.size());
  constexpr StringLiteral Digits("0123456789abcdefgh");
  if (!S.consume_front("NtB") || S.size() < 2 ||
      S[0] != Digits[Offset - 1] || S[1] != '_')
    return {};
  S = S.drop_front(2);
  StringRef Method = S;
  if (!consumeIdentifier(S) || !consumeTypePath(S) || !consumeIdentifier(S) ||
      !consumeTypePath(S) || !S.consume_front("EB") || S.size() != 2 ||
      S[0] != Digits[Offset + 1] || S[1] != '_')
    return {};
  // Without the ordinal these offsets are 4 and 6, encoded as B3_ and B5_.
  raw_svector_ostream(Out) << "_RINvX" << Module << "NtB3_"
                           << Method.drop_back(2) << "5_";
  return StringRef(Out.data(), Out.size());
}

static bool writeImportSignature(
    const Module &M, SmallVectorImpl<char> &Key,
    SmallVectorImpl<char> &Imports, bool BeforeOptimization,
    SmallVectorImpl<MachineCaller> *Callers = nullptr) {
  if (M.getNamedMetadata("llvm.dbg.cu") || !M.getModuleInlineAsm().empty() ||
      !M.alias_empty() || !M.ifunc_empty())
    return false;
  StringSet<> Stable;
  DenseMap<const Function *, StringRef> Project;
  SmallString<128> Storage;
  for (const Function &F : M) {
    if (!F.isDeclaration()) {
      // ordinaryModule already rejects assembly for no-debug objects. Keep
      // the proof closed if used independently: assembly may refer to an
      // external symbol without a use in the IR.
      for (const BasicBlock &BB : F)
        for (const Instruction &I : BB)
          if (auto *Call = dyn_cast<CallBase>(&I); Call && Call->isInlineAsm())
            return false;
      continue;
    }
    Storage.clear();
    StringRef Path = BeforeOptimization
                         ? genericProviderPath(F.getName())
                         : genericImportPath(F.getName(), Storage);
    if (Path.empty() || !isDirectImport(F))
      continue;
    // The assembler drops the LLVM name escape, so reject the other
    // spelling as well as any ambiguity in the projected import table.
    auto [It, Unique] = Stable.insert(Path);
    if (!Unique || Stable.size() > 256 || M.getNamedValue(Path) ||
        M.getNamedValue(("\1" + F.getName()).str()))
      return false;
    Project[&F] = It->getKey();
    Imports.append(F.getName().begin(), F.getName().end());
    Imports.push_back('\0');
  }
  if (Project.empty() || Imports.size() > (1u << 20))
    return false;
  auto GetName = [&](const Function &F) {
    auto It = Project.find(&F);
    return It == Project.end() ? F.getName() : It->second;
  };
  if (BeforeOptimization)
    return writeProjectedOptimizerInput(M, Key, GetName);
  if (Callers) {
    if (writeMachineCallerInput(M, Key, GetName, *Callers))
      return true;
    Callers->clear();
    Key.clear();
  }
  return writeProjectedMachineInput(M, Key, GetName);
}

bool ohm::writeProviderOptimizerSignature(const Module &M,
                                          SmallVectorImpl<char> &Key,
                                          SmallVectorImpl<char> &Imports) {
  return writeImportSignature(M, Key, Imports, /*BeforeOptimization=*/true);
}

bool ohm::writeMachineImportSignature(const Module &M,
                                      SmallVectorImpl<char> &Key,
                                      SmallVectorImpl<char> &Imports) {
  return writeImportSignature(M, Key, Imports, /*BeforeOptimization=*/false);
}

bool ohm::writeMachineImportSignature(
    const Module &M, SmallVectorImpl<char> &Key,
    SmallVectorImpl<char> &Imports, SmallVectorImpl<MachineCaller> &Callers) {
  return writeImportSignature(M, Key, Imports, /*BeforeOptimization=*/false,
                              &Callers);
}

bool ohm::rebindMachineImports(StringRef Object, StringRef Old,
                               StringRef Current, SmallVectorImpl<char> &Output) {
  if (Old.empty() || Current.empty() || Old.back() || Current.back())
    return false;
  StringMap<StringRef> Renames;
  while (!Old.empty() && !Current.empty()) {
    auto [Before, OldTail] = Old.split('\0');
    auto [After, NewTail] = Current.split('\0');
    if (Before.empty() || After.empty())
      return false;
    if (Before != After) {
      SmallString<128> A, B;
      StringRef Path = genericImportPath(Before, A);
      if (Path.empty() || Path != genericImportPath(After, B) ||
          !Renames.try_emplace(Before, After).second)
        return false;
    }
    Old = OldTail;
    Current = NewTail;
  }
  return Old.empty() && Current.empty() && !Renames.empty() &&
         renameObjectImports(Object, Renames, Output);
}
