//===- OhmTraitImports.cpp - Relocatable Rust method imports -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "OhmTraitImports.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/StringTableBuilder.h"
#include "llvm/Object/ELFTypes.h"
#include <set>

#include "llvm/DebugInfo/DWARF/OhmDwarfRebase.h"
#include "llvm/Support/raw_ostream.h"
using namespace llvm;
// The integrated assembler places direct, unused aliases in one contiguous
// run of external symbols in module order. Their instruction and data
// sections belong to the definitions, not to the aliases. Rebuild the two
// tables and repair every reference to a shifted symbol. Accept only the
// x86-64 section layout whose complete index consumers are handled here.
bool llvm::ohm::rebindMachineAliases(StringRef Object, unsigned OldCount,
                                     ArrayRef<MachineAlias> Aliases,
                                     SmallVectorImpl<char> &Output) {
  using Header = object::ELF64LE::Ehdr;
  using Section = object::ELF64LE::Shdr;
  using Symbol = object::ELF64LE::Sym;
  using Relocation = object::ELF64LE::Rela;
  if (OldCount < 3 || OldCount > 16384 || Aliases.size() < 3 ||
      Aliases.size() > 16384 || Object.size() < sizeof(Header) ||
      Object.size() > (128u << 20))
    return false;
  Header H;
  memcpy(&H, Object.data(), sizeof(H));
  if (!H.checkMagic() || H.getFileClass() != ELF::ELFCLASS64 ||
      H.getDataEncoding() != ELF::ELFDATA2LSB || H.e_type != ELF::ET_REL ||
      H.e_machine != ELF::EM_X86_64 || H.e_ehsize != sizeof(H) || H.e_flags ||
      H.e_version != ELF::EV_CURRENT || H.e_entry || H.e_phnum || H.e_phoff ||
      H.e_shentsize != sizeof(Section) || H.e_shoff < sizeof(H) ||
      H.e_shoff >= Object.size() ||
      Object.size() - H.e_shoff != size_t(H.e_shnum) * sizeof(Section) ||
      !H.e_shstrndx || H.e_shstrndx >= H.e_shnum ||
      H.e_shnum >= ELF::SHN_LORESERVE)
    return false;
  SmallVector<Section, 0> Sections(H.e_shnum);
  memcpy(Sections.data(), Object.data() + H.e_shoff, Object.size() - H.e_shoff);
  auto &Strings = Sections[H.e_shstrndx];
  auto &Symtab = Sections.back();
  Section Empty{};
  if (memcmp(&Sections.front(), &Empty, sizeof(Section)) ||
      Strings.sh_addralign != 1 || Strings.sh_link || Strings.sh_info ||
      Symtab.sh_addralign != 8 || Symtab.sh_offset % 8 ||
      Strings.sh_type != ELF::SHT_STRTAB || Strings.sh_flags ||
      Strings.sh_offset > H.e_shoff ||
      Strings.sh_size > H.e_shoff - Strings.sh_offset ||
      alignTo(Strings.sh_offset + Strings.sh_size, 8) != H.e_shoff ||
      Symtab.sh_type != ELF::SHT_SYMTAB || Symtab.sh_flags ||
      Symtab.sh_link != H.e_shstrndx || Symtab.sh_entsize != sizeof(Symbol) ||
      Symtab.sh_size % sizeof(Symbol) || Symtab.sh_offset < sizeof(H) ||
      Symtab.sh_offset > Strings.sh_offset ||
      Symtab.sh_size > Strings.sh_offset - Symtab.sh_offset)
    return false;
  const unsigned Count = Symtab.sh_size / sizeof(Symbol);
  if (Count < OldCount || Count > (1u << 18) || !Symtab.sh_info ||
      Symtab.sh_info > Count)
    return false;
  auto Table = Object.substr(Strings.sh_offset, Strings.sh_size);
  if (Table.empty() || Table.front() || Table.back())
    return false;
  // Bound work even for heavily shared string-table suffixes.
  uint64_t Budget = 64u << 20;
  auto lookup = [&](unsigned Offset) -> std::optional<StringRef> {
    if (Offset >= Table.size())
      return std::nullopt;
    StringRef Tail = Table.drop_front(Offset);
    size_t End = Tail.take_front(Budget).find(char(0));
    if (End == StringRef::npos)
      return std::nullopt;
    Budget -= End + 1;
    return Tail.take_front(End);
  };
  SmallVector<StringRef, 0> SectionNames;
  for (auto [I, S] : enumerate(Sections)) {
    auto Name = lookup(S.sh_name);
    if (!Name || (I && !Name->starts_with(".")) ||
        (S.sh_flags & ELF::SHF_LINK_ORDER))
      return false;
    SectionNames.push_back(*Name);
  }
  SmallVector<Symbol, 0> Symbols(Count);
  memcpy(Symbols.data(), Object.data() + Symtab.sh_offset, Symtab.sh_size);
  SmallVector<StringRef, 0> Names;
  DenseMap<StringRef, unsigned> Indices;
  for (auto [I, S] : enumerate(Symbols)) {
    auto N = lookup(S.st_name);
    if (!N || (S.getBinding() == ELF::STB_LOCAL) != (I < Symtab.sh_info) ||
        N->contains('@') || S.st_shndx == ELF::SHN_XINDEX ||
        (!N->empty() && !Indices.try_emplace(*N, I).second))
      return false;
    Names.push_back(*N);
  }
  unsigned Begin = Indices.lookup(Aliases.front().Name);
  if (!Begin || Begin < Symtab.sh_info || Begin > Count - OldCount)
    return false;
  unsigned End = Begin + OldCount;
  auto InRun = [=](unsigned I) { return Begin <= I && I < End; };
  auto Function = [&](unsigned I) {
    const auto &S = Symbols[I];
    return S.getBinding() == ELF::STB_GLOBAL && S.getType() == ELF::STT_FUNC &&
           S.st_other == ELF::STV_DEFAULT && !S.st_value && S.st_size &&
           S.st_shndx && S.st_shndx < Sections.size() &&
           Sections[S.st_shndx].sh_type == ELF::SHT_PROGBITS &&
           Sections[S.st_shndx].sh_flags ==
               (ELF::SHF_ALLOC | ELF::SHF_EXECINSTR) &&
           S.st_size == Sections[S.st_shndx].sh_size;
  };
  // Prove the entire run, including its boundaries. Each old alias has
  // exactly one definition outside the run, in a named function section.
  // A shifted, shortened or interrupted run cannot consume a real function.
  SmallVector<unsigned, 0> Owners(Sections.size(), 0);
  for (unsigned I = Symtab.sh_info; I != Count; ++I) {
    if (InRun(I) || Symbols[I].getType() != ELF::STT_FUNC)
      continue;
    auto Sec = Symbols[I].st_shndx;
    if (!Function(I) || Owners[Sec])
      return false;
    StringRef N = SectionNames[Sec];
    if (!N.consume_front(".text."))
      return false;
    N.consume_front("unlikely.");
    if (N != Names[I])
      return false;
    Owners[Sec] = I;
  }
  for (unsigned I = Begin; I != End; ++I)
    if (!Names[I].starts_with("_R") || !Function(I) ||
        !Owners[Symbols[I].st_shndx])
      return false;
  int Delta = int(Aliases.size()) - int(OldCount);
  int Shift = Delta * int(sizeof(Symbol));
  auto Adjust = [&](uint32_t &I) {
    if (I >= Count || InRun(I))
      return false;
    if (I >= End)
      I += Delta;
    return true;
  };
  SmallVector<char, 0> Bytes;
  Bytes.append(Object.begin(), Object.begin() + Symtab.sh_offset);
  StringTableBuilder Builder(StringTableBuilder::ELF);
  SmallVector<StringRef, 0> NewNames;
  auto Add = [&](Symbol S, StringRef Name) {
    Bytes.append(reinterpret_cast<const char *>(&S),
                 reinterpret_cast<const char *>(&S) + sizeof(S));
    NewNames.push_back(Name);
    if (!Name.empty())
      Builder.add(Name);
  };
  for (unsigned I = 0; I < Begin; ++I)
    Add(Symbols[I], Names[I]);
  DenseSet<StringRef> NewAliases;
  for (const auto &[Name, Target] : Aliases) {
    auto I = Indices.lookup(Target);
    if (!Name.starts_with("_R") || Name.size() > 4096 ||
        !llvm::all_of(Name,
                      [](unsigned char C) { return isAlnum(C) || C == '_'; }) ||
        !NewAliases.insert(Name).second || !I || InRun(I) || !Function(I) ||
        (Indices.contains(Name) && !InRun(Indices.lookup(Name))))
      return false;
    Add(Symbols[I], Name);
  }
  for (unsigned I = End; I < Count; ++I)
    Add(Symbols[I], Names[I]);
  uint64_t Next = Symtab.sh_offset + Symtab.sh_size;
  for (auto [I, S] : enumerate(Sections)) {
    if (I)
      Builder.add(SectionNames[I]);
    if (!I || &S == &Strings || &S == &Symtab)
      continue;
    if (S.sh_type == ELF::SHT_RELA) {
      if (S.sh_offset != Next || S.sh_size > Strings.sh_offset - Next ||
          S.sh_entsize != sizeof(Relocation) ||
          S.sh_size % sizeof(Relocation) || S.sh_link != Sections.size() - 1 ||
          !S.sh_info || S.sh_info >= Sections.size() || S.sh_addralign != 8 ||
          (Sections[S.sh_info].sh_type != ELF::SHT_PROGBITS &&
           Sections[S.sh_info].sh_type != ELF::SHT_X86_64_UNWIND))
        return false;
      S.sh_offset += Shift;
      uint64_t Limit = Next + S.sh_size;
      for (; Next < Limit; Next += sizeof(Relocation)) {
        Relocation R;
        memcpy(&R, Object.data() + Next, sizeof(R));
        uint32_t Sym = R.getSymbol(false);
        if (R.r_offset >= Sections[S.sh_info].sh_size || !Adjust(Sym))
          return false;
        R.setSymbol(Sym, false);
        auto *Data = reinterpret_cast<const char *>(&R);
        Bytes.append(Data, Data + sizeof(R));
      }
      continue;
    }
    if (S.sh_offset < sizeof(H) || S.sh_offset > Symtab.sh_offset ||
        S.sh_size > Symtab.sh_offset - S.sh_offset)
      return false;
    if (S.sh_type == ELF::SHT_GROUP) {
      uint32_t Index = S.sh_info;
      if (S.sh_entsize != 4 || S.sh_size < 8 || S.sh_size % 4 ||
          S.sh_link != Sections.size() - 1 || !Index || !Adjust(Index))
        return false;
      S.sh_info = Index;
    } else if (S.sh_link || (S.sh_type != ELF::SHT_PROGBITS &&
                             S.sh_type != ELF::SHT_X86_64_UNWIND))
      return false;
  }
  if (Next != Strings.sh_offset)
    return false;
  Builder.finalize();
  if (Builder.getSize() > (128u << 20))
    return false;
  for (auto [I, Name] : enumerate(NewNames))
    support::endian::write32le(Bytes.data() + Symtab.sh_offset +
                                   I * sizeof(Symbol),
                               Name.empty() ? 0 : Builder.getOffset(Name));
  for (auto [I, Name] : enumerate(SectionNames))
    if (!Name.empty())
      Sections[I].sh_name = Builder.getOffset(Name);
  Symtab.sh_size += Shift;
  Strings.sh_offset = Bytes.size();
  Strings.sh_size = Builder.getSize();
  H.e_shoff = alignTo(Bytes.size() + Builder.getSize(), 8);
  Bytes.resize(H.e_shoff + Sections.size() * sizeof(Section), 0);
  Builder.write(reinterpret_cast<uint8_t *>(Bytes.data() + Strings.sh_offset));
  memcpy(Bytes.data(), &H, sizeof(H));
  memcpy(Bytes.data() + H.e_shoff, Sections.data(),
         Sections.size() * sizeof(Section));
  Output.swap(Bytes);
  return true;
}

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

struct CallerChange {
  std::string File;
  unsigned Before, After, Column;
  bool Dead;
  std::string Getter = {};
};

// Require every live old tail exactly once and every dead or replacement
// tail zero times, including unaligned and overlapping occurrences. When
// separate searches would exceed the scan budget, check all tails together.
static bool checkCallerTails(StringRef Object, ArrayRef<CallerChange> Callers) {
  constexpr size_t Limit = 64u << 20;
  if (Object.size() < 16 || Object.size() > Limit)
    return false;
  if (Callers.size() <= Limit / Object.size()) {
    for (const auto &C : Callers) {
      char Tail[16];
      support::endian::write64le(Tail, C.File.size());
      support::endian::write32le(Tail + 8, C.Before);
      support::endian::write32le(Tail + 12, C.Column);
      StringRef Pattern(Tail, sizeof(Tail));
      size_t First = Object.find(Pattern);
      if ((First == StringRef::npos) != C.Dead ||
          (!C.Dead && Object.find(Pattern, First + 1) != StringRef::npos))
        return false;
      support::endian::write32le(Tail + 8, C.After);
      if (Object.contains(Pattern))
        return false;
    }
    return true;
  }

  // Cap auxiliary storage and charge the scan plus every candidate window
  // against the same budget. An ordered table bounds each full-key lookup
  // even for adversarial inputs. The first byte is only a prefilter.
  if (Callers.size() > 4096)
    return false;
  bool Prefix[256] = {};
  using Tail = std::pair<uint64_t, uint64_t>;
  std::map<Tail, bool> Required;
  for (const auto &C : Callers) {
    Prefix[uint8_t(C.File.size())] = true;
    auto add = [&](unsigned Line, bool Needed) {
      Tail Key{C.File.size(), Line | (uint64_t(C.Column) << 32)};
      return Required.try_emplace(Key, Needed).first->second == Needed;
    };
    if (!add(C.Before, !C.Dead) || !add(C.After, false))
      return false;
  }
  size_t Remaining = (Limit - Object.size()) / 16;
  const char *Last = Object.end() - 16;
  for (const char *P = Object.begin(); P <= Last; ++P) {
    if (!Prefix[uint8_t(*P)])
      continue;
    if (!Remaining)
      return false;
    --Remaining;
    auto It = Required.find({support::endian::read64le(P),
                             support::endian::read64le(P + 8)});
    if (It == Required.end())
      continue;
    if (!It->second)
      return false;
    It->second = false;
  }
  return none_of(Required, [](const auto &Entry) { return Entry.second; });
}

// Mirror rustc's dwarf_certificate::compare. Require an unambiguous,
// monotone line mapping for each changed file. Unchanged files must preserve
// every coordinate. Rebase only after validating the complete certificate.
bool compareLines(StringRef Previous, StringRef Current, ohm::SourceMap &Map,
                  SmallVectorImpl<CallerChange> &Callers,
                  std::optional<ohm::CallContinuation> &Split) {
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
      Old.Bytes.size() < uint64_t(Count) * 8 ||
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
  if (Old.Bytes.size() >= 4 &&
      support::endian::read32le(Old.Bytes.data()) == UINT32_MAX) {
    if (!Old.word(Count) || !New.word(NewCount) || Count != NewCount ||
        !Old.word(Count) || !New.word(NewCount) || Count != NewCount ||
        !Count || Count > Old.Bytes.size() / 12)
      return false;
    SmallDenseSet<StringRef> Getters;
    for (unsigned I = 0; I != Count; ++I) {
      StringRef Path, Other, Getter, NewGetter;
      unsigned A, B;
      if (!Old.field(Path) || !New.field(Other) || Path != Other ||
          Path.empty() || Path.contains('\0') || !Old.field(Getter) ||
          !New.field(NewGetter) || Getter != NewGetter ||
          !Getter.starts_with("_R") || !Getters.insert(Getter).second ||
          !all_of(Getter, [](char C) { return isAlnum(C) || C == '_'; }) ||
          !Old.word(A) || !New.word(B) || !A || !B)
        return false;
      if (A != B)
        Callers.push_back({Path.str(), A, B, 0, false, Getter.str()});
    }
    if (!Old.Bytes.empty() || !New.Bytes.empty())
      return false;
  } else if (!Old.Bytes.empty()) {
    auto pair = [&](uint32_t &N) {
      uint32_t Other;
      return Old.word(N) && New.word(Other) && N == Other;
    };
    auto move = [&](unsigned File, unsigned Before, unsigned After) {
      auto It = Map.find(Paths[File]);
      return Before && After &&
             (It == Map.end()
                  ? Before == After
                  : It->second.try_emplace(Before, After).first->second ==
                        After);
    };
    if (!pair(Count) || Count > Old.Bytes.size() / 20)
      return false;
    for (unsigned I = 0; I != Count; ++I) {
      unsigned F, A, Call, Read, Open, B, NewCall, NewRead, NewOpen;
      if (!pair(F) || F >= Paths.size() || !Old.word(A) || !Old.word(Call) ||
          !Old.word(Read) || !Old.word(Open) || !New.word(B) ||
          !New.word(NewCall) || !New.word(NewRead) || !New.word(NewOpen))
        return false;
      if (Call == NewCall && Read == NewRead) {
        if (!move(F, A, B) || !move(F, Open, NewOpen))
          return false;
        continue;
      }
      // A split introduces exactly two new lines, the expression and the
      // following brace. The unmodified prefix remains on its original line.
      auto File = Map.find(Paths[F]);
      if (Split || File == Map.end() || !A || A != Open || !B ||
          NewOpen != B + 1 || !NewOpen || !Read || !NewRead || Call <= Read ||
          Call > 127 || NewCall > 127 || NewCall <= NewRead ||
          Call - Read != NewCall - NewRead || !File->second.count(A) ||
          File->second.at(A) + 1 != B)
        return false;
      Split =
          ohm::CallContinuation{Paths[F], A, Call, Read, B, NewCall, NewRead};
    }
    if (!pair(Count) || Count > Old.Bytes.size() / 16)
      return false;
    for (unsigned I = 0; I != Count; ++I) {
      unsigned F, A, B, Col, Dead;
      if (!pair(F) || F >= Paths.size() || !Old.word(A) || !New.word(B) ||
          !pair(Col) || !Col || !pair(Dead) || Dead > 1 || !move(F, A, B))
        return false;
      if (A == B)
        continue;
      StringRef Path = Paths[F];
      if (!Path.consume_front(OldDir) || !Path.consume_front("/") ||
          Path.empty())
        return false;
      Callers.push_back({Path.str(), A, B, Col, bool(Dead)});
    }
    if (!Old.Bytes.empty()) {
      if (!pair(Count) || !Count || Count > Old.Bytes.size() / 4)
        return false;
      // A change in eligibility does not itself change the column. Changing
      // a column still requires global uniqueness in both input modules.
      constexpr unsigned Unique = 1u << 16;
      for (unsigned I = 0; I != Count; ++I) {
        unsigned A, B;
        if (!Old.word(A) || !New.word(B) || A >= 2 * Unique ||
            B >= 2 * Unique || !uint16_t(A) || !uint16_t(B) ||
            (uint16_t(A) != uint16_t(B) && !(A & B & Unique)))
          return false;
      }
    }
    if (!Old.Bytes.empty() || !New.Bytes.empty())
      return false;
    if (Split) {
      for (auto [From, To] : Map.at(Split->Path))
        if (To == Split->NewLine || To == Split->NewLine + 1)
          return false;
    }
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
static StringRef methodPath(StringRef Name, SmallVectorImpl<char> &Storage,
                            StringRef *Leaf = nullptr, bool Local = false) {
  StringRef Rest = Name;
  if (!Rest.consume_front("_RNvMs"))
    return Leaf ? StringRef() : traitImportMethodPath(Name);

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
  // Local helper names also allow an impl in an immediate child of
  // the receiver module. Its parent path begins two bytes later.
  constexpr StringLiteral Digits("0123456789abcdefg");
  if (!Rest.consume_front("NtB") || Rest.size() < 2 ||
      Rest[1] != '_' ||
      (Rest[0] != Digits[Offset - 1] &&
       !(Local && ModulePath.starts_with("NtNt") &&
         Rest[0] == Digits[Offset + 1])))
    return {};
  Rest = Rest.drop_front(2);
  StringRef ReceiverAndMethod = Rest;
  if (!consumeIdentifier(Rest))
    return {};
  StringRef Method = Rest;
  if (!consumeIdentifier(Rest) || !Rest.empty())
    return {};

  if (Leaf) {
    *Leaf = Method.drop_while(isDigit);
    return Name.drop_back(Leaf->size());
  }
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

// Recognize a paired identifier change in an internal helper and one of
// its direct imports. Retain both complete paths, including the method
// prefixes, ordinal and encoded byte lengths. Only the final underscore-
// delimited word is separately bound, and it must agree on both methods.
struct HelperPair {
  StringRef Helper, Import, Display, Token;
  bool parse(StringRef Local, StringRef Callee) {
    SmallString<0> Unused;
    StringRef Leaf;
    if (methodPath(Local, Unused, &Display, true).empty() ||
        methodPath(Callee, Unused, &Leaf).empty())
      return false;
    Token = Display.rsplit('_').second;
    if (Token.empty() || Token != Leaf.rsplit('_').second ||
        !all_of(Token, [](char C) { return C >= 'a' && C <= 'z'; }))
      return false;
    Helper = Local.drop_back(Token.size());
    Import = Callee.drop_back(Token.size());
    return true;
  }
};

static const Function *pairedHelper(const Function &F, HelperPair &Pair) {
  if (!F.hasHiddenVisibility() || !F.hasOneUse())
    return nullptr;
  auto *CB = cast<CallBase>(*F.user_begin());
  if (!CB->getParent() || CB->getCalledFunction() != &F ||
      CB->hasOperandBundles() || (!isa<CallInst>(CB) && !isa<InvokeInst>(CB)))
    return nullptr;
  const auto *H = CB->getFunction();
  if (!H || H->getParent() != F.getParent() || !H->hasInternalLinkage() ||
      !H->hasGlobalUnnamedAddr() ||
      !H->hasOneUse() || H->hasComdat() || H->hasSection() ||
      H->isUsedByMetadata() || H->isVarArg() || H->getAddressSpace() ||
      !H->getSubprogram() || !Pair.parse(H->getName(), F.getName()))
    return nullptr;
  auto *Caller = dyn_cast<CallBase>(*H->user_begin());
  auto *SP = H->getSubprogram();
  if (!Caller || !Caller->getParent() || !Caller->getFunction() ||
      Caller->getFunction()->getParent() != F.getParent() ||
      Caller->getCalledFunction() != H || Caller->hasOperandBundles() ||
      (!isa<CallInst>(Caller) && !isa<InvokeInst>(Caller)) ||
      Caller->getFunction() == H || !SP->isLocalToUnit() ||
      SP->getName() != Pair.Display || SP->getLinkageName() != H->getName() ||
      H->getParent()->getNamedValue(("\1" + H->getName()).str()))
    return nullptr;
  // A matching read-only data import in this same helper supplies a
  // witness for which method pair to consider. The data symbol itself
  // is still checked by the ordinary import and relocation guards.
  for (const BasicBlock &BB : *H)
    for (const Instruction &I : BB)
      if (const auto *Use = dyn_cast<CallBase>(&I))
        for (const auto &Arg : Use->args())
          if (auto *G = dyn_cast<GlobalVariable>(Arg.get());
              G && !staticImportPath(G->getName()).empty() &&
              G->getName().rsplit('_').second.equals_insensitive(Pair.Token) &&
              directDataImport(*G))
            return H;
  return nullptr;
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

  const auto *Units = M.getNamedMetadata("llvm.dbg.cu");
  const auto *CU = Units && Units->getNumOperands() == 1
                       ? dyn_cast<DICompileUnit>(Units->getOperand(0))
                       : nullptr;
  bool Lines = CU && CU->getEmissionKind() == DICompileUnit::LineTablesOnly &&
               !CU->getDebugInfoForProfiling();
  const Function *Helper = nullptr, *Partner = nullptr;
  StringRef ImportPath;
  size_t ImportOffset = 0;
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
    HelperPair Pair;
    if (Lines && !Helper && (Helper = pairedHelper(F, Pair))) {
      ImportPath = It->getKey();
      auto Bind = [&](const Function *Fn, StringRef Prefix) {
        auto Key = (Prefix + ".ohm.word").str();
        auto [Entry, Added] = Seen.insert(Key);
        if (!Added || M.getNamedValue(Key))
          return false;
        Paths[Fn] = Entry->getKey();
        return true;
      };
      if (!Bind(Helper, Pair.Helper) || !Bind(&F, Pair.Import))
        return false;
      Partner = &F;
      ImportOffset = Imports.size();
    }
    Imports.append(F.getName().begin(), F.getName().end());
    Imports.push_back('\0');
  }
  // Keep separate external data declarations distinct even when they
  // belong to the same module. The closed bitcode binds each use to
  // its exact declaration index, including the argument attributes.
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
  // Keep the ordinary probe roster and retry its exact certificate if a
  // projected metadata string also has another use. Neither pass mutates IR.
  bool Reserved = Helper && any_of(M.global_objects(), [](const auto &G) {
    return G.hasSection() && G.getSection().starts_with(".debug");
  });
  if (Reserved ||
      !writeProjectedDwarfHelperCertificate(M, Stream, GetName, HasBarrier,
                                             Helper)) {
    if (!Helper)
      return false;
    Paths.erase(Helper);
    Paths[Partner] = ImportPath;
    Certificate.clear();
    if (!writeProjectedDwarfImportCertificate(M, Stream, GetName, HasBarrier))
      return false;
  } else if (Helper) {
    auto Tag = (".helper." + Helper->getName() + "|").str();
    Imports.insert(Imports.begin() + ImportOffset, Tag.begin(), Tag.end());
  }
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
// indices for simple renames. Splitting an import must instead insert
// one symbol and repair all references to shifted indices.
static bool renameObjectImports(StringRef Object,
                                const StringMap<StringRef> &Renames,
                                SmallVectorImpl<char> &Output,
                                ArrayRef<CallerChange> Callers = {},
                                std::pair<StringRef, StringRef> Display = {},
                                StringRef SplitSite = {},
                                ArrayRef<StringRef> ExpectedSites = {}) {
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
  DenseMap<size_t, StringRef> GetterSymbols;
  DenseMap<StringRef, unsigned> GetterSections;
  for (const auto &C : Callers)
    if (!C.Getter.empty())
      GetterSections.try_emplace(C.Getter, 0);
  unsigned SplitIndex = 0, SplitSection = 0;
  SmallDenseSet<unsigned, 8> ExpectedSections;
  SmallDenseSet<StringRef, 8> SeenSites;
  SmallDenseSet<unsigned, 8> MultipleOwners, FunctionSections;
  if (!SplitSite.empty()) {
    if (Renames.size() != 1 || ExpectedSites.size() < 2 ||
        ExpectedSites.size() > 8 || !Callers.empty() ||
        !Display.first.empty() || H.e_shnum >= ELF::SHN_LORESERVE ||
        SymSec != &Sections.back() || Symbols.size() > (1u << 18))
      return false;
  }
  for (auto &S : Symbols) {
    if (S.st_name >= Table.size())
      return false;
    StringRef Name(Table.data() + S.st_name);
    if (auto It = GetterSections.find(Name); It != GetterSections.end()) {
      if (It->second || S.getType() != ELF::STT_FUNC ||
          S.getBinding() != ELF::STB_LOCAL || S.st_value || S.st_size != 8 ||
          !S.st_shndx || S.st_shndx >= Sections.size())
        return false;
      It->second = S.st_shndx;
    }
    if (!SplitSite.empty() && S.st_shndx == ELF::SHN_XINDEX)
      return false;
    if (!SplitSite.empty() && S.getType() == ELF::STT_FUNC &&
        !FunctionSections.insert(S.st_shndx).second)
      MultipleOwners.insert(S.st_shndx);
    if (!SplitSite.empty() && is_contained(ExpectedSites, Name)) {
      if (!SeenSites.insert(Name).second ||
          !ExpectedSections.insert(S.st_shndx).second ||
          S.getType() != ELF::STT_FUNC || S.st_value ||
          S.getBinding() != ELF::STB_LOCAL || !S.st_shndx ||
          S.st_shndx >= Sections.size())
        return false;
      if (Name == SplitSite) {
        if (SplitSection)
          return false;
        SplitSection = S.st_shndx;
      }
      auto &Code = Sections[S.st_shndx];
      if (!S.st_size || S.st_size != Code.sh_size ||
          Code.sh_flags != (ELF::SHF_ALLOC | ELF::SHF_EXECINSTR) ||
          StringRef(Table.data() + Code.sh_name) != (".text." + Name).str())
        return false;
    }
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
      if (SplitSite.empty()) {
        Name = It->second;
      } else {
        if (!DataImports.contains(Names.size()))
          return false;
        SplitIndex = Names.size();
        Builder.add(It->second);
      }
      Changed.insert(Names.size());
    }
    Names.push_back(Name);
    if (!Name.empty())
      Builder.add(Name);
  }
  if (!SplitSite.empty() && (!SplitIndex || !SplitSection ||
                             ExpectedSections.size() != ExpectedSites.size() ||
                             any_of(ExpectedSections, [&](unsigned I) {
                               return MultipleOwners.contains(I);
                             })))
    return false;
  if (Seen.size() != Renames.size())
    return false;
  // A private rustc caller record occupies one 24-byte relocation-bearing
  // section. Match by the resolved filename bytes and the entire old tuple,
  // never by a guessed symbol suffix. A dead formal must have disappeared.
  SmallVector<std::pair<size_t, unsigned>> LinePatches;
  if (!Callers.empty()) {
    DenseMap<uint32_t, const Section *> Relocs;
    SmallVector<std::pair<size_t, size_t>, 0> Ranges;
    for (const auto &S : Sections) {
      if (S.sh_type == ELF::SHT_RELA &&
          !Relocs.try_emplace(S.sh_info, &S).second)
        return false;
      if (S.sh_type != ELF::SHT_NOBITS && S.sh_size)
        Ranges.emplace_back(S.sh_offset, S.sh_offset + S.sh_size);
    }
    llvm::sort(Ranges);
    size_t End = sizeof(Header);
    for (auto [Begin, Next] : Ranges) {
      if (Begin < End)
        return false;
      End = Next;
    }
    using Position = std::tuple<StringRef, unsigned, unsigned>;
    std::map<Position, const CallerChange *> Wanted;
    std::set<Position> Destinations;
    for (const auto &C : Callers)
      if (!Wanted.emplace(Position{C.File, C.Before, C.Column}, &C).second ||
          !Destinations.emplace(C.File, C.After, C.Column).second)
        return false;
    // Unused IR arguments can survive lowering (e.g. optnone or a shared
    // .data.rel.ro). Section names can't prove absence. Require each live
    // tail to be unique in the original bytes, and no unused or replacement
    // tail anywhere. Bound the work for objects with many moved records.
    if (!checkCallerTails(Object, Callers))
      return false;
    DenseMap<unsigned, unsigned> Owners;
    DenseMap<unsigned, StringRef> Getters;
    for (auto [I, S] : enumerate(Sections)) {
      if (S.sh_type != ELF::SHT_PROGBITS || S.sh_size != 24 ||
          S.sh_flags != (ELF::SHF_ALLOC | ELF::SHF_WRITE) ||
          S.sh_addralign != 8 || S.sh_name >= Table.size() ||
          !StringRef(Table.data() + S.sh_name)
               .starts_with(".data.rel.ro..Lanon."))
        continue;
      auto *Rel = Relocs.lookup(I);
      if (!Rel || Rel->sh_size != sizeof(Relocation))
        continue;
      Relocation R;
      memcpy(&R, Object.data() + Rel->sh_offset, sizeof(R));
      if (R.r_offset || R.getType(false) != ELF::R_X86_64_64 ||
          R.getSymbol(false) >= Symbols.size() || R.r_addend < 0)
        continue;
      const Symbol &Sym = Symbols[R.getSymbol(false)];
      if (Sym.getType() != ELF::STT_SECTION ||
          Sym.getBinding() != ELF::STB_LOCAL || Sym.st_value || Sym.st_size ||
          !Sym.st_shndx || Sym.st_shndx >= Sections.size())
        continue;
      const auto &Str = Sections[Sym.st_shndx];
      if (Str.sh_type != ELF::SHT_PROGBITS ||
          uint64_t(R.r_addend) >= Str.sh_size)
        continue;
      const char *Data = Object.data() + S.sh_offset;
      uint64_t Size = support::endian::read64le(Data + 8);
      unsigned Col = support::endian::read32le(Data + 20);
      if (!Size || support::endian::read64le(Data))
        continue;
      if (!Col) {
        if (Str.sh_flags != ELF::SHF_ALLOC || Str.sh_entsize ||
            Str.sh_addralign != 1 || R.r_addend || Size != Str.sh_size ||
            Relocs.contains(Sym.st_shndx) ||
            !StringRef(Table.data() + Str.sh_name).starts_with(".rodata..Lanon."))
          continue;
      } else if (Str.sh_flags !=
                     (ELF::SHF_ALLOC | ELF::SHF_MERGE | ELF::SHF_STRINGS) ||
                 Str.sh_entsize != 1 || Size >= Str.sh_size - R.r_addend ||
                 Object[Str.sh_offset + R.r_addend + Size])
        continue;
      StringRef Name = Object.substr(Str.sh_offset + R.r_addend, Size);
      Position Key{Name, support::endian::read32le(Data + 16), Col};
      auto It = Wanted.find(Key);
      if (It == Wanted.end()) {
        if (Destinations.count(Key))
          return false;
        continue;
      }
      if (!It->second || It->second->Dead || S.sh_offset < sizeof(Header))
        return false;
      LinePatches.emplace_back(S.sh_offset + 16, It->second->After);
      Owners.try_emplace(I, 0);
      if (!Col)
        Getters.try_emplace(I, It->second->Getter);
      It->second = nullptr;
    }
    for (const auto &W : Wanted)
      if (W.second && !W.second->Dead)
        return false;
    // Use the same RIP-relative address checks as for imported data.
    for (auto [I, S] : enumerate(Symbols)) {
      auto It = Owners.find(S.st_shndx);
      if (It == Owners.end())
        continue;
      if (S.getType() != ELF::STT_SECTION || S.getBinding() != ELF::STB_LOCAL ||
          S.st_value || S.st_size || It->second++)
        return false;
      DataImports.insert(I);
      Changed.insert(I);
      if (auto GI = Getters.find(S.st_shndx); GI != Getters.end())
        GetterSymbols.try_emplace(I, GI->second);
    }
    for (auto [Index, Count] : Owners)
      if (Count != 1)
        return false;
  }

  // Only the display name of a fully inlined helper may survive. Refuse
  // any other occurrence of either name, including a retained definition,
  // an outlined clone, inline assembly, or a string in application data.
  // A same-width replacement preserves offsets and relocation addends.
  size_t DebugIndex = 0, NameOffset = 0;
  if (!Display.first.empty()) {
    NameOffset = Object.find(Display.first);
    if (Display.first.size() != Display.second.size() ||
        NameOffset == StringRef::npos || !NameOffset ||
        Object.find(Display.first, NameOffset + 1) != StringRef::npos ||
        Object.contains(Display.second))
      return false;
    for (auto [I, S] : enumerate(Sections)) {
      if (StringRef(Table.data() + S.sh_name) != ".debug_str")
        continue;
      if (!I || DebugIndex || S.sh_type != ELF::SHT_PROGBITS ||
          S.sh_flags != (ELF::SHF_MERGE | ELF::SHF_STRINGS) ||
          S.sh_entsize != 1 || S.sh_addralign != 1 ||
          S.sh_offset < sizeof(Header) || NameOffset < S.sh_offset ||
          NameOffset + Display.first.size() >= S.sh_offset + S.sh_size ||
          (NameOffset != S.sh_offset && Object[NameOffset - 1]) ||
          Object[NameOffset + Display.first.size()])
        return false;
      DebugIndex = I;
    }
    if (!DebugIndex)
      return false;
    const Section &Str = Sections[DebugIndex];
    for (auto [I, S] : enumerate(Sections))
      if (I != DebugIndex && S.sh_type != ELF::SHT_NOBITS && S.sh_size &&
          S.sh_offset < Str.sh_offset + Str.sh_size &&
          S.sh_offset + S.sh_size > Str.sh_offset)
        return false;
    for (const auto &S : Symbols)
      if (S.st_shndx == ELF::SHN_XINDEX ||
          (S.st_shndx == DebugIndex &&
           (S.getType() != ELF::STT_SECTION ||
            S.getBinding() != ELF::STB_LOCAL || S.st_value || S.st_size)))
        return false;
  }
  bool FoundName = false;
  // Every surviving reference must be an ordinary code relocation. In
  // particular refuse imports that occur as addresses in data or DWARF.
  SmallDenseSet<size_t> Referenced;
  SmallDenseSet<uint32_t> CodeTargets, SplitTargets;
  uint32_t Highest = 0, Insert = 0;
  uint64_t Redirect = 0;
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
    if (DebugIndex && Rel.sh_info == DebugIndex)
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
      if (DebugIndex && Symbols[Id].st_shndx == DebugIndex) {
        const auto &Str = Sections[DebugIndex];
        if (R.getType(false) != ELF::R_X86_64_32 || R.r_addend < 0 ||
            uint64_t(R.r_addend) >= Str.sh_size)
          return false;
        size_t Off = Str.sh_offset + R.r_addend;
        if (Off >= NameOffset && Off <= NameOffset + Display.first.size()) {
          if (Off != NameOffset || FoundName ||
              StringRef(Table.data() + Target.sh_name) != ".debug_info" ||
              Target.sh_type != ELF::SHT_PROGBITS || Target.sh_flags ||
              Target.sh_size < 4 || R.r_offset > Target.sh_size - 4 ||
              support::endian::read32le(Object.data() + Target.sh_offset +
                                        R.r_offset))
            return false;
          FoundName = true;
        }
      }
      if (CheckData) {
        if ((Off && R.r_offset <= Previous) || R.r_offset < Occupied)
          return false;
        Previous = R.r_offset;
      }
      if (SplitIndex && CheckData) {
        // Each isolated IR user owns an entire distinct function section.
        // Require one address LEA in each, leaving no instruction or data
        // reference whose target would have to be inferred from a count.
        if (Id == SplitIndex) {
          if (!ExpectedSections.contains(Rel.sh_info) ||
              !SplitTargets.insert(Rel.sh_info).second)
            return false;
          if (Rel.sh_info == SplitSection) {
            if (Id > Highest || Highest + 1 >= Symbols.size())
              return false;
            Insert = Highest + 1;
            Redirect = Rel.sh_offset + Off;
          }
        }
        Highest = std::max(Highest, Id);
      }
      if (!Changed.contains(Id))
        continue;
      if (Target.sh_type != ELF::SHT_PROGBITS ||
          !(Target.sh_flags & ELF::SHF_EXECINSTR) || Target.sh_size < 4 ||
          R.r_offset > Target.sh_size - 4 || R.r_addend != -4)
        return false;
      if (auto G = GetterSymbols.find(Id); G != GetterSymbols.end()) {
        // Only the address returned by this exact private getter may
        // reference the record. Bind the complete LEA and RET section.
        if (Referenced.contains(Id) || Target.sh_size != 8 ||
            GetterSections.lookup(G->second) != Rel.sh_info ||
            Target.sh_flags != (ELF::SHF_ALLOC | ELF::SHF_EXECINSTR) ||
            R.r_offset != 3 || Rel.sh_size != sizeof(Relocation) ||
            StringRef(Table.data() + Target.sh_name) !=
                (".text." + G->second).str() ||
            Object.substr(Target.sh_offset, 8) !=
                StringRef("\x48\x8d\x05\0\0\0\0\xc3", 8))
          return false;
      }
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
                                   Type == ELF::R_X86_64_GOTPCREL ||
                                   Type == ELF::R_X86_64_GOTPCRELX ||
                                   Type == ELF::R_X86_64_REX_GOTPCRELX ||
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
  if ((DebugIndex && !FoundName) || Referenced.size() != Changed.size())
    return false;
  if (SplitIndex) {
    if (!Redirect || SplitTargets.size() != ExpectedSites.size() ||
        Insert < SymSec->sh_info || Insert >= Symbols.size())
      return false;
    // The assembler creates this new undefined symbol at first reference,
    // immediately after the preceding external seen in code order.
    if (Symbols[Insert].st_shndx != ELF::SHN_UNDEF)
      return false;
    // In this layout, the .symtab precedes the ordered relocation sections.
    // Append one symbol slot before the next global. Index-bearing sections
    // can only be RELA or a group with a signature index.
    SmallVector<std::pair<size_t, size_t>, 0> Ranges;
    for (auto &S : Sections) {
      if (S.sh_type != ELF::SHT_NULL && S.sh_type != ELF::SHT_PROGBITS &&
          S.sh_type != ELF::SHT_NOBITS && S.sh_type != ELF::SHT_RELA &&
          S.sh_type != ELF::SHT_GROUP && S.sh_type != ELF::SHT_SYMTAB &&
          S.sh_type != ELF::SHT_STRTAB && S.sh_type != ELF::SHT_X86_64_UNWIND)
        return false;
      if (S.sh_link &&
          (S.sh_link != size_t(SymSec - Sections.data()) ||
           (S.sh_type != ELF::SHT_RELA && S.sh_type != ELF::SHT_GROUP)) &&
          &S != SymSec)
        return false;
      if (S.sh_type == ELF::SHT_GROUP &&
          (S.sh_link != size_t(SymSec - Sections.data()) ||
           S.sh_info >= Symbols.size()))
        return false;
      if (S.sh_type != ELF::SHT_NOBITS && S.sh_size)
        Ranges.emplace_back(S.sh_offset, S.sh_offset + S.sh_size);
    }
    llvm::sort(Ranges);
    size_t End = sizeof(Header);
    for (auto [Begin, Next] : Ranges) {
      if (Begin < End)
        return false;
      End = Next;
    }
    uint64_t Tail = SymSec->sh_offset + SymSec->sh_size;
    for (const auto &S : Sections)
      if (S.sh_offset >= Tail &&
          (S.sh_addralign > 8 || (&S != &StrSec && S.sh_type != ELF::SHT_RELA)))
        return false;
    Symbol NewSymbol = Symbols[SplitIndex];
    Symbols.insert(Symbols.begin() + Insert, NewSymbol);
    Names.insert(Names.begin() + Insert, Renames.begin()->second);
  }
  Builder.finalize();
  if (Builder.getSize() > (128u << 20))
    return false;
  for (auto &S : Sections)
    if (S.sh_name)
      S.sh_name = Builder.getOffset(Table.data() + S.sh_name);
  for (auto [S, Name] : zip_equal(Symbols, Names))
    if (S.st_name)
      S.st_name = Builder.getOffset(Name);
  Output.assign(Object.begin(), Object.begin() + StrSec.sh_offset);
  if (SplitIndex) {
    uint64_t Tail = SymSec->sh_offset + SymSec->sh_size;
    for (auto &S : Sections) {
      if (S.sh_type == ELF::SHT_GROUP && S.sh_info >= Insert)
        S.sh_info = S.sh_info + 1;
      if (S.sh_type == ELF::SHT_RELA) {
        for (size_t Off = 0; Off < S.sh_size; Off += sizeof(Relocation)) {
          uint64_t Pos = S.sh_offset + Off;
          Relocation R;
          memcpy(&R, Object.data() + Pos, sizeof(R));
          uint32_t Id = R.getSymbol(false);
          if (Pos == Redirect || Id >= Insert) {
            R.setSymbolAndType(Pos == Redirect ? Insert : Id + 1,
                               R.getType(false), false);
            memcpy(Output.data() + Pos, &R, sizeof(R));
          }
        }
      }
      if (S.sh_offset >= Tail)
        S.sh_offset += sizeof(Symbol);
    }
    Output.insert(Output.begin() + Tail, sizeof(Symbol), 0);
    SymSec->sh_size += sizeof(Symbol);
  }
  StrSec.sh_size = Builder.getSize();
  H.e_shoff = alignTo(StrSec.sh_offset + StrSec.sh_size, 8);
  if (DebugIndex)
    memcpy(Output.data() + NameOffset, Display.second.data(),
           Display.second.size());
  for (auto [Off, Line] : LinePatches)
    support::endian::write32le(Output.data() + Off, Line);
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
  std::pair<StringRef, StringRef> Display;
  bool SeenHelper = false;
  StringMap<StringRef> Renames;
  while (!Old.empty() && !Current.empty()) {
    auto [Before, OldTail] = Old.split('\0');
    auto [After, NewTail] = Current.split('\0');
    if (Before.empty() || After.empty())
      return false;
    bool Paired = Before.starts_with(".helper.");
    if (Paired != After.starts_with(".helper."))
      return false;
    if (Paired) {
      auto [Local, Callee] = Before.drop_front(8).split('|');
      auto [NewLocal, NewCallee] = After.drop_front(8).split('|');
      HelperPair A, B;
      if (SeenHelper || !A.parse(Local, Callee) ||
          !B.parse(NewLocal, NewCallee) || A.Helper != B.Helper ||
          A.Import != B.Import || A.Token.size() != B.Token.size())
        return false;
      SeenHelper = true;
      if (Before != After) {
        if (!Renames.try_emplace(Callee, NewCallee).second)
          return false;
        Display = {A.Display, B.Display};
      }
    } else if (Before != After &&
               (!sameMethodPath(Before, After) ||
                !Renames.try_emplace(Before, After).second))
      return false;
    Old = OldTail;
    Current = NewTail;
  }
  if (!Old.empty() || !Current.empty())
    return false;
  if (BeforeLines == AfterLines)
    return !Renames.empty() &&
           renameObjectImports(Object, Renames, Output, {}, Display);
  SourceMap Map;
  SmallVector<CallerChange, 0> Callers;
  std::optional<CallContinuation> Split;
  if (!compareLines(BeforeLines, AfterLines, Map, Callers, Split))
    return false;
  if (Map.empty() && (!Renames.empty() || !Callers.empty()))
    return renameObjectImports(Object, Renames, Output, Callers, Display);
  auto Rebased = rebaseDwarf4WithContinuation(
      MemoryBufferRef(Object, "cached trait donor"), Map,
      Split ? &*Split : nullptr);
  if (!Rebased) {
    consumeError(Rebased.takeError());
    return false;
  }
  if (Renames.empty() && Callers.empty()) {
    Output.assign(Rebased->Bytes.begin(), Rebased->Bytes.end());
    return true;
  }
  return renameObjectImports(
      StringRef(Rebased->Bytes.data(), Rebased->Bytes.size()), Renames, Output,
      Callers, Display);
}

// A monomorphic receiver and trait, with a single nominal method type
// argument. Both the receiver's module and the instantiating crate must
// refer to the same local path. Erase only the impl ordinal and the two
// offsets that depend on its encoded length.
static StringRef genericImportPath(StringRef Name, SmallVectorImpl<char> &Out) {
  StringRef S = Name;
  if (!S.consume_front("_RINvXs"))
    return {};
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

bool ohm::writeMachineImportSignature(const Module &M,
                                      SmallVectorImpl<char> &Key,
                                      SmallVectorImpl<char> &Imports) {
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
    StringRef Path = genericImportPath(F.getName(), Storage);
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
  return writeProjectedMachineInput(M, Key, [&](const Function &F) {
    auto It = Project.find(&F);
    return It == Project.end() ? F.getName() : It->second;
  });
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

// A repeated hidden static may be split into two declarations after a lint
// edit. This proof is only for machine emission. In particular the optimizer
// must run with both real identities and all their normal alias information.
static bool isolatedUses(GlobalVariable &G, SmallVectorImpl<StringRef> &Names) {
  if (staticImportPath(G.getName()).empty() || !directDataImport(G) ||
      G.isExternallyInitialized() || G.isConstant() || G.hasNUsesOrMore(9) ||
      G.getName().size() > 4096 || G.getAttributes().hasAttributes() ||
      G.hasSanitizerMetadata() || G.hasPartition() || G.getCodeModel() ||
      !G.isDSOLocal() ||
      G.getDLLStorageClass() != GlobalValue::DefaultStorageClass)
    return false;
  for (auto &U : G.uses()) {
    auto *CB = cast<CallBase>(U.getUser());
    auto *Callee = CB->getCalledFunction();
    if (!CB->getParent() || !CB->getFunction() ||
        CB->getFunction()->getParent() != G.getParent() ||
        !Callee->isDeclaration() || !Callee->getName().starts_with("_R") ||
        Callee->getParent() != G.getParent() || !CB->getType()->isVoidTy())
      return false;
    auto Arg = CB->getArgOperandNo(&U);
    if (CB->paramHasAttr(Arg, Attribute::ByVal) ||
        CB->paramHasAttr(Arg, Attribute::InAlloca) ||
        CB->paramHasAttr(Arg, Attribute::StructRet) ||
        CB->paramHasAttr(Arg, Attribute::Preallocated))
      return false;
    auto &F = *CB->getFunction();
    if (!F.getName().starts_with("_R") || F.hasComdat() || F.hasSection() ||
        F.getName().size() > 4096 || !F.hasInternalLinkage() ||
        F.hasAddressTaken() || F.hasPrefixData() || F.hasPrologueData() ||
        F.hasFnAttribute(Attribute::Naked) ||
        !all_of(F.getName(), [](char C) { return isAlnum(C) || C == '_'; }) ||
        is_contained(Names, F.getName()))
      return false;
    Names.push_back(F.getName());
  }
  return !Names.empty();
}

bool ohm::splitDataStatic(Module &M, StringRef PriorObject, StringRef Manifest,
                          std::string &Saved, SmallVectorImpl<char> &Output) {
  const auto &T = M.getTargetTriple();
  if (T.getArch() != Triple::x86_64 || !T.isOSLinux() ||
      !T.isOSBinFormatELF() || M.getDataLayout().getPointerSize() != 8 ||
      M.getDwarfVersion() != 4 || !M.getModuleInlineAsm().empty() ||
      !M.ifunc_empty() || M.getCodeViewFlag())
    return false;
  // No IR or assembler name can use an escape, version syntax or a custom
  // ELF section to refer to an additional symbol outside its use list.
  if (!M.getComdatSymbolTable().empty() || M.getDataLayout().getGlobalPrefix())
    return false;
  for (const auto &V : M.global_values())
    if (V.hasSection() || V.getName().starts_with(".") ||
        V.getName().starts_with("\1") || V.getName().contains('@') ||
        (isa<GlobalVariable>(V) &&
         cast<GlobalVariable>(V).hasImplicitSection()))
      return false;
  // Keep a short inventory of data declarations and use counts. This is
  // only a prefilter. The authoritative key covers every module operand.
  SmallVector<std::pair<GlobalVariable *, unsigned>> Statics;
  bool Repeated = false;
  for (auto &G : M.globals()) {
    SmallVector<StringRef, 8> Sites;
    if (isolatedUses(G, Sites)) {
      if (Statics.size() == 4096)
        return false;
      Repeated |= Sites.size() >= 2;
      Statics.emplace_back(&G, Sites.size());
    }
  }
  if (Statics.size() < 2 || (PriorObject.empty() && !Repeated))
    return false;
  // The only inline asm allowed by the enclosing cache is a fixed
  // register barrier. Check the condition here as well before projecting
  // !srcloc or relying on the closed symbol inventory.
  for (const Function &F : M)
    for (const BasicBlock &BB : F)
      for (const Instruction &I : BB)
        if (auto *C = dyn_cast<CallBase>(&I);
            C && C->isInlineAsm() && !isRegisterBarrier(*C))
          return false;
  auto Certificate = [&](std::string &Cert) {
    raw_string_ostream Out(Cert);
    return writeSplitMachineCertificate(M, Out);
  };
  if (PriorObject.empty()) {
    std::string Cert;
    if (!Certificate(Cert) || Cert.size() > (32u << 20))
      return false;
    raw_string_ostream OS(Saved);
    for (auto [G, Count] : Statics) {
      OS << G->getName() << '\0' << char(Count);
      for (auto *U : G->users())
        OS << cast<CallBase>(U)->getFunction()->getName() << '\0';
    }
    OS << '\0' << Cert;
    return false;
  }
  SmallVector<StringRef, 8> DonorOrder;
  GlobalVariable *Earlier = nullptr, *Added = nullptr;
  for (auto [G, Count] : Statics) {
    auto [Name, Tail] = Manifest.split('\0');
    if (Name != G->getName()) {
      if (Added || Count != 1)
        return false;
      Added = G;
      continue;
    }
    if (Tail.empty())
      return false;
    if (Count != unsigned(Tail.front())) {
      if (Earlier || Count + 1 != unsigned(Tail.front()))
        return false;
      Earlier = G;
    }
    Manifest = Tail.drop_front();
    if (unsigned(Tail.front()) > 8)
      return false;
    for (unsigned I = 0, N = unsigned(Tail.front()); I < N; ++I) {
      auto [Name, Next] = Manifest.split('\0');
      if (Name.empty() || Next.empty())
        return false;
      if (G == Earlier)
        DonorOrder.push_back(Name);
      Manifest = Next;
    }
  }
  if (!Earlier || !Added || !Manifest.consume_front(StringRef("\0", 1)) ||
      Earlier->getValueType() != Added->getValueType() ||
      Earlier->getAlign() != Added->getAlign() ||
      Earlier->getUnnamedAddr() != Added->getUnnamedAddr() ||
      staticImportPath(Earlier->getName()) !=
          staticImportPath(Added->getName()))
    return false;
  auto &One = *Added->use_begin();
  auto *Caller = cast<CallBase>(One.getUser())->getFunction();
  if (any_of(Earlier->users(), [&](User *U) {
        return cast<CallBase>(U)->getFunction() == Caller;
      }))
    return false;
  // The donor use list can place the projected call anywhere. Its
  // remaining users must retain exact relative order before projection.
  SmallVector<StringRef, 8> CurrentOrder;
  if (!isolatedUses(*Earlier, CurrentOrder) ||
      CurrentOrder.size() + 1 != DonorOrder.size())
    return false;
  unsigned Pos = llvm::find(DonorOrder, Caller->getName()) - DonorOrder.begin();
  if (Pos == DonorOrder.size())
    return false;
  CurrentOrder.insert(CurrentOrder.begin() + Pos, Caller->getName());
  if (CurrentOrder != DonorOrder)
    return false;
  std::string Current;
  {
    // Pin only the newly introduced operand to its old slot. The relative
    // order of all remaining uses is already identical. Restore both the
    // operand and declaration position even when serialization declines.
    auto Next = std::next(Added->getIterator());
    One.set(Earlier);
    Added->removeFromParent();
    auto Restore = scope_exit([&] {
      M.insertGlobalVariable(Next, Added);
      One.set(Added);
    });
    auto Position = [&](const Use &U) {
      auto &F = *cast<CallBase>(U.getUser())->getFunction();
      return llvm::find(DonorOrder, F.getName());
    };
    Earlier->sortUseList(
        [&](const Use &U, const Use &V) { return Position(U) < Position(V); });
    if (!Certificate(Current))
      return false;
  }
  SourceMap Map;
  SmallVector<CallerChange> Changes;
  std::optional<CallContinuation> Transfer;
  if (!compareLines(Manifest, Current, Map, Changes, Transfer) ||
      !Changes.empty() || Transfer)
    return false;
  StringMap<StringRef> Renames;
  Renames.try_emplace(Earlier->getName(), Added->getName());
  auto Write = [&](StringRef Object) {
    return renameObjectImports(Object, Renames, Output, {}, {},
                               Caller->getName(), DonorOrder);
  };
  if (Map.empty())
    return Write(PriorObject);
  auto Rebased = rebaseDwarf4WithContinuation(
      MemoryBufferRef(PriorObject, "static donor"), Map, nullptr);
  if (!Rebased) {
    consumeError(Rebased.takeError());
    return false;
  }
  return Write(StringRef(Rebased->Bytes.data(), Rebased->Bytes.size()));
}
