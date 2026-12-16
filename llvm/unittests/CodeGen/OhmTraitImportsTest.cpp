//===- OhmTraitImportsTest.cpp - Trait import cache tests -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "../../lib/CodeGen/OhmLocationSections.h"
#include "../../lib/CodeGen/OhmTraitImports.h"
#include "llvm/Analysis/MemoryBuiltins.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Object/ELFTypes.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Target/TargetMachine.h"
#include "gtest/gtest.h"

using namespace llvm;

namespace {
using Bytes = SmallVector<char, 0>;
constexpr StringLiteral
    Name("_RNvYNtCs1_5types4ItemNtCs2_6traits5Trait6methodCs3_3old");
constexpr StringLiteral
    Longer("_RNvYNtCs1_5types4ItemNtCs2_6traits5Trait6methodCs4_8newcrate");
constexpr StringLiteral
    Other("_RNvYNtCs1_5types4ItemNtCs2_6traits5Trait6secondCs4_8newcrate");

static std::string withLines(StringRef Provider, unsigned Line, char Checksum) {
  return ("target triple = \"x86_64-unknown-linux-gnu\"\n"
          "declare i32 @" +
          Provider +
          "()\n"
          "define i32 @caller() !dbg !4 {\n"
          "  %v = call i32 @" +
          Provider +
          "(), !dbg !7\n"
          "  ret i32 %v, !dbg !8\n}\n"
          "!llvm.dbg.cu = !{!0}\n"
          "!llvm.module.flags = !{!1, !2}\n"
          "!0 = distinct !DICompileUnit(language: DW_LANG_Rust, file: !3, "
          "producer: \"rustc\", isOptimized: true, runtimeVersion: 0, "
          "emissionKind: LineTablesOnly)\n"
          "!1 = !{i32 7, !\"Dwarf Version\", i32 4}\n"
          "!2 = !{i32 2, !\"Debug Info Version\", i32 3}\n"
          "!3 = !DIFile(filename: \"lib.rs\", directory: \"/test\", "
          "checksumkind: CSK_MD5, checksum: \"" +
          std::string(32, Checksum) +
          "\")\n"
          "!4 = distinct !DISubprogram(name: \"caller\", scope: !3, file: !3, "
          "line: 1, type: !5, scopeLine: 1, spFlags: DISPFlagDefinition | "
          "DISPFlagOptimized, unit: !0)\n"
          "!5 = !DISubroutineType(types: !6)\n!6 = !{}\n"
          "!7 = !DILocation(line: " +
          Twine(Line) +
          ", column: 1, scope: !4)\n"
          "!8 = !DILocation(line: " +
          Twine(Line + 1) + ", column: 1, scope: !4)\n")
      .str();
}

static std::string source(StringRef Import, StringRef Literal = Name) {
  // The symbol @old and section "ld" share suffixes with the provider.
  return (Twine(withLines(Import, 80, 'a')) +
          "@old = constant i32 1\n"
          "@literal = constant [" +
          Twine(Literal.size()) + " x i8] c\"" + Literal +
          "\", section \"ld\"\n")
      .str();
}
static std::unique_ptr<Module> read(LLVMContext &C, StringRef IR) {
  SMDiagnostic Error;
  auto M = parseAssemblyString(IR, Error, C);
  EXPECT_TRUE(M) << Error.getMessage().str();
  return M;
}

static bool signature(StringRef IR, Bytes &Input) {
  LLVMContext C;
  auto M = read(C, IR);
  Bytes Names;
  return M && ohm::writeTraitImportSignature(*M, Input, Names);
}

constexpr StringLiteral Barrier =
    R"(asm sideeffect inteldialect "/* ${0:q} */", "r,~{dirflag},~{fpsr},~{flags}")";

static std::string withBarrier(StringRef Asm, unsigned Cookie,
                               unsigned Operand = 1) {
  std::string IR = withLines(Name, 10, 'a');
  IR.insert(IR.find("  %v"),
            ("  call void " + Asm + "(i64 " + Twine(Operand) +
             "), !srcloc !{i64 " + Twine(Cookie) + "}, !dbg !7\n")
                .str());
  return IR;
}

TEST(OhmTraitImports, RegisterBarrierProjectsOnlyDiagnosticLocation) {
  Bytes Before, After, Changed;
  ASSERT_TRUE(signature(withBarrier(Barrier, 100), Before));
  ASSERT_TRUE(signature(withBarrier(Barrier, 200), After));
  EXPECT_EQ(Before, After);

  ASSERT_TRUE(signature(withBarrier(Barrier, 200, 2), Changed));
  EXPECT_NE(Before, Changed);

  auto WithOtherLocation = [](unsigned Cookie) {
    std::string IR = withBarrier(Barrier, Cookie);
    IR.insert(IR.find(", !dbg !8"), ", !srcloc !{i64 " +
                                         std::to_string(Cookie) + "}");
    return IR;
  };
  Before.clear();
  After.clear();
  ASSERT_TRUE(signature(WithOtherLocation(100), Before));
  ASSERT_TRUE(signature(WithOtherLocation(200), After));
  EXPECT_NE(Before, After);

  auto WithTwoLocations = [](unsigned Cookie) {
    std::string IR = withBarrier(Barrier, Cookie);
    IR.insert(IR.find("!{i64 ") + 2, "i64 50, ");
    return IR;
  };
  Before.clear();
  After.clear();
  ASSERT_TRUE(signature(WithTwoLocations(100), Before));
  ASSERT_TRUE(signature(WithTwoLocations(200), After));
  EXPECT_NE(Before, After);
}

TEST(OhmTraitImports, RefusesOtherAssemblyAlongsideRegisterBarrier) {
  for (StringRef Other : {
           R"(asm sideeffect inteldialect "/* ${0:q} */", "i,~{dirflag},~{fpsr},~{flags}")",
           R"(asm sideeffect inteldialect "/* ${0:q} */\0A.include \22file.s\22", "r,~{dirflag},~{fpsr},~{flags}")",
           R"(asm sideeffect inteldialect "/* ${0:c} */", "r,~{dirflag},~{fpsr},~{flags}")",
           R"(asm sideeffect "/* ${0:q} */", "r,~{dirflag},~{fpsr},~{flags}")",
       }) {
    std::string IR = withBarrier(Barrier, 100);
    IR.insert(IR.find("  %v"), ("  call void " + Other + "(i64 1)\n").str());
    Bytes Key;
    EXPECT_FALSE(signature(IR, Key)) << Other.str();
  }
}

TEST(OhmTraitImports, EmptyImportRosterHasCompleteProof) {
  auto Capture = [](StringRef IR, Bytes &Key, Bytes &Manifest) {
    LLVMContext C;
    auto M = read(C, IR);
    return M && ohm::writeTraitImportSignature(
                    *M, Key, Manifest, [](StringRef Names) {
                      return Names.empty();
                    });
  };
  auto Baseline = withLines("ordinary", 80, 'a');
  Bytes Key, Manifest, ChangedKey, ChangedManifest, SameKey, SameManifest;
  ASSERT_TRUE(Capture(Baseline, Key, Manifest));
  ASSERT_TRUE(Capture(withLines("other", 80, 'a'), ChangedKey, ChangedManifest));
  EXPECT_NE(Key, ChangedKey);
  EXPECT_NE(Manifest, ChangedManifest);
  ASSERT_TRUE(Capture(Baseline, SameKey, SameManifest));
  EXPECT_EQ(Key, SameKey);
  EXPECT_EQ(Manifest, SameManifest);

  Bytes MovedKey, MovedManifest;
  ASSERT_TRUE(Capture(withLines("ordinary", 82, 'b'), MovedKey, MovedManifest));
  EXPECT_EQ(Key, MovedKey);
  EXPECT_NE(Manifest, MovedManifest);
}

TEST(OhmTraitImports, KeepsLiteralAndMethodInKey) {
  LLVMContext C;
  auto M = read(C, source(Name));
  ASSERT_TRUE(M);
  Bytes Base, Names, Current, ChangedLiteral, ChangedMethod;
  ASSERT_TRUE(ohm::writeTraitImportSignature(*M, Base, Names));
  EXPECT_TRUE(M->getFunction(Name));
  EXPECT_TRUE(
      StringRef(Names.data(), Names.size()).drop_back().ends_with(Name));
  ASSERT_TRUE(signature(source(Longer), Current));
  EXPECT_EQ(Base, Current);
  ASSERT_TRUE(signature(source(Longer, Longer), ChangedLiteral));
  EXPECT_NE(Base, ChangedLiteral);
  ASSERT_TRUE(signature(source(Other), ChangedMethod));
  EXPECT_NE(Base, ChangedMethod);
}

constexpr StringLiteral FirstImpl("_RNvMs_NtCs1_5types3mapNtB4_4Item6method");
constexpr StringLiteral LaterImpl("_RNvMs0_NtCs1_5types3mapNtB5_4Item6method");

TEST(OhmTraitImports, KeepsInherentMethodReceiverModuleAndMethod) {
  Bytes First, Later;
  ASSERT_TRUE(signature(source(FirstImpl), First));
  ASSERT_TRUE(signature(source(LaterImpl), Later));
  EXPECT_EQ(First, Later);
  for (StringRef Other : {"_RNvMs0_NtCs2_5types3mapNtB5_4Item6method",
                          "_RNvMs0_NtCs1_5types3setNtB5_4Item6method",
                          "_RNvMs0_NtCs1_5types3mapNtB5_5Other6method",
                          "_RNvMs0_NtCs1_5types3mapNtB5_4Item6second"}) {
    Bytes Changed;
    ASSERT_TRUE(signature(source(Other), Changed));
    EXPECT_NE(First, Changed);
  }
}

TEST(OhmTraitImports, RequiresUnambiguousInherentModuleBackreference) {
  for (StringRef Name : {"_RNvMs0_NtCs1_5types3mapNtB4_4Item6method",
                         "_RNvMs0_NtCs1_5types3mapNtB7_4Item6method",
                         "_RNvMs01_NtCs1_5types3mapNtB6_4Item6method",
                         "_RNvMs_NtCs1_5types3mapNtB4_4Item6methodCs1_5types",
                         "_RNvMNaNtCs1_5types3mapNtB4_4Item6method"}) {
    Bytes Key;
    EXPECT_FALSE(signature(source(Name), Key));
  }
  Bytes Key;
  EXPECT_FALSE(
      signature(source(FirstImpl) +
                    "declare i32 @_RNvMNtCs1_5types3mapNtB2_4Item6method()\n",
                Key));
}
TEST(OhmTraitImports, SkipsSerializationForUnchangedImports) {
  LLVMContext C;
  auto M = read(C, source(Name));
  ASSERT_TRUE(M);
  Bytes Input, Names;
  bool Checked = false;
  auto ShouldProbe = [&](StringRef Imports) {
    Checked = true;
    EXPECT_EQ(Imports.drop_back(), Name);
    EXPECT_TRUE(Imports.ends_with(StringRef("\0", 1)));
    return false;
  };
  EXPECT_FALSE(ohm::writeTraitImportSignature(*M, Input, Names, ShouldProbe));
  EXPECT_TRUE(Checked);
  EXPECT_TRUE(Input.empty());
}

TEST(OhmTraitImports, ChecksAssemblerNameAliasesInBothGenerations) {
  auto withAlias = [](StringRef Provider, StringRef Raw) {
    return (source(Provider) + "declare i32 @\"\\01" + Raw + "\"()\n" +
            "define i32 @other() { %v = call i32 @\"\\01" + Raw +
            "\"() ret i32 %v }\n")
        .str();
  };
  Bytes Key;
  // A second call has an explicit assembler name. Rebinding its shared
  // relocation in the donor or merging it with the new provider is ambiguous.
  EXPECT_FALSE(signature(withAlias(Name, Name), Key));
  EXPECT_TRUE(signature(withAlias(Longer, Name), Key));
  EXPECT_TRUE(signature(withAlias(Name, Longer), Key));
  EXPECT_FALSE(signature(withAlias(Longer, Longer), Key));
}

TEST(OhmTraitImports, RequiresUnambiguousDirectImport) {
  Bytes B;
  EXPECT_FALSE(signature(source("ordinary_function"), B));
  EXPECT_FALSE(signature(source("_RNvYNtCs1_5types4ItemCs3_3old"), B));
  EXPECT_FALSE(signature(
      source(Name) + ("@ptr = constant ptr @" + Name + "\n").str(), B));
  EXPECT_FALSE(signature(source(Name) + "module asm \"nop\"\n", B));
  EXPECT_FALSE(signature(source(Name) + "define void @f() { call void asm "
                                        "sideeffect \"\", \"\"() ret void }\n",
                         B));
  EXPECT_FALSE(signature(source(Name) + ("declare i32 @" + Longer +
                                         "()\n"
                                         "define i32 @f() { %v = call i32 @" +
                                         Longer + "() ret i32 %v }\n")
                                            .str(),
                         B));
}

#if defined(__linux__) && defined(__x86_64__) && defined(LLVM_NATIVE_TARGET)
static bool emit(StringRef IR, Bytes &Object, bool DataSections = false,
                 bool FunctionSections = false,
                 function_ref<void(Module &)> Prepare = nullptr) {
  if (InitializeNativeTarget() || InitializeNativeTargetAsmPrinter())
    return false;
  LLVMContext C;
  auto M = read(C, IR);
  if (!M)
    return false;
  std::string Error;
  auto *Target = TargetRegistry::lookupTarget(M->getTargetTriple(), Error);
  if (!Target)
    return false;
  TargetOptions Options;
  Options.DataSections = DataSections;
  Options.FunctionSections = FunctionSections;
  std::unique_ptr<TargetMachine> TM(Target->createTargetMachine(
      M->getTargetTriple(), "x86-64", "", Options, Reloc::PIC_));
  if (!TM)
    return false;
  M->setDataLayout(TM->createDataLayout());
  if (Prepare)
    Prepare(*M);
  raw_svector_ostream Stream(Object);
  legacy::PassManager PM;
  if (TM->addPassesToEmitFile(PM, Stream, nullptr, CodeGenFileType::ObjectFile))
    return false;
  PM.run(*M);
  return true;
}

static std::string locations(unsigned Line, unsigned Column,
                             unsigned Declarations = 510) {
  std::string IR =
      "target triple = \"x86_64-unknown-linux-gnu\"\n"
      "@file = private unnamed_addr constant [5 x i8] c\"a.rs\\00\", align 1\n"
      "declare void @_Rcallee(ptr)\n";
  raw_string_ostream OS(IR);
  for (unsigned I = 0; I < Declarations; ++I)
    OS << "declare void @other" << I << "()\n";
  for (unsigned I = 0; I < 256; ++I) {
    char Tail[16];
    support::endian::write64le(Tail, 4);
    support::endian::write32le(Tail + 8, Line + I);
    support::endian::write32le(Tail + 12, Column);
    OS << "@loc" << I
       << " = private unnamed_addr constant <{ ptr, [16 x i8] }> "
          "<{ ptr @file, [16 x i8] c\"";
    for (unsigned char C : Tail)
      OS << '\\' << hexdigit(C >> 4) << hexdigit(C & 15);
    OS << "\" }>, align 8\n";
  }
  OS << "define void @caller() {\n";
  for (unsigned I = 0; I < 256; ++I)
    OS << "call void @_Rcallee(ptr @loc" << I << ")\n";
  OS << "ret void\n}\n";
  return IR;
}

static bool buildLocations(StringRef Text, ohm::LocationSections &Locations,
                           std::vector<std::string> &Key, Bytes &Object,
                           bool HasBarrier) {
  return emit(Text, Object, false, false, [&](Module &M) {
    Locations.prepare(
        M, CodeModel::Small, [&](StringRef Field) { Key.push_back(Field.str()); },
        HasBarrier);
    Key.emplace_back();
    raw_string_ostream OS(Key.back());
    M.print(OS, nullptr);
    M.appendModuleInlineAsm(Locations.definitions());
  });
}

// Keep the module small enough that a line change alone is not projected.
static std::string summaries(unsigned Line, StringRef Short, bool WrongSize) {
  std::string IR = locations(Line, 9, 0);
  raw_string_ostream OS(IR);
  unsigned N = Short.size();
  OS << "@short = private unnamed_addr constant [" << N << " x i8] c\"" << Short
     << "\", align 1\n"
     << "@long = private unnamed_addr constant [" << N + 7 << " x i8] c\""
     << Short
     << ".\\0A\\0Amore\", align 1\n"
        "declare void @_Rtext(ptr, i64)\n"
        "define void @describe() {\n"
        "call void @_Rtext(ptr @short, i64 "
     << N
     << ")\n"
        "call void @_Rtext(ptr @long, i64 "
     << N + 7 << ")\n";
  if (WrongSize)
    OS << "call void @_Rtext(ptr @short, i64 " << N - 1 << ")\n";
  OS << "ret void\n}\n";
  return IR;
}

TEST(OhmTraitImports, DescriptionPaddingIsNotPartOfTheObject) {
  LLVMContext C;
  auto M = read(C, summaries(1, "a", false));
  ASSERT_TRUE(M);
  // Existing strings and their replacements must stay in address space 0.
  M->setDataLayout("e-p:64:64-G1");
  ohm::LocationSections L;
  L.prepare(*M, CodeModel::Small, [](StringRef) {}, false);
  ASSERT_FALSE(L.definitions().empty());

  // After inlining a callee, llvm.objectsize with the minimum flag must
  // not promise more bytes than the original string contains.
  ObjectSizeOpts Opts;
  Opts.EvalMode = ObjectSizeOpts::Mode::Min;
  const uint64_t OriginalSizes[] = {1, 8}; // "a" and "a.\n\nmore"
  unsigned Calls = 0;
  for (auto &I : M->getFunction("describe")->getEntryBlock()) {
    auto *Call = dyn_cast<CallInst>(&I);
    if (!Call)
      continue;
    ASSERT_LT(Calls, 2u);
    uint64_t Size;
    if (getObjectSize(Call->getArgOperand(0), Size, M->getDataLayout(), nullptr,
                      Opts))
      EXPECT_LE(Size, OriginalSizes[Calls]);
    ++Calls;
  }
  EXPECT_EQ(Calls, 2u);
}

TEST(OhmTraitImports, MovedLinesAndDescriptionsMatchFreshELF) {
  ASSERT_FALSE(InitializeNativeTargetAsmParser());
  ohm::LocationSections Old, New;
  Bytes A, B;
  std::vector<std::string> KA, KB;
  ASSERT_TRUE(buildLocations(summaries(1, "Short", false), Old, KA, A, false));
  ASSERT_TRUE(
      buildLocations(summaries(5, "Longer text", false), New, KB, B, false));
  ASSERT_FALSE(New.definitions().empty());
  ASSERT_EQ(KA, KB);
  ASSERT_NE(A, B);
  std::string Cached(A.begin(), A.end());
  ASSERT_TRUE(New.restore(Cached));
  EXPECT_EQ(Cached, std::string(B.begin(), B.end()));
  ASSERT_TRUE(Old.restore(Cached));
  EXPECT_EQ(Cached, std::string(A.begin(), A.end()));
}

TEST(OhmTraitImports, DifferentLengthAtSecondCallRetainsDescription) {
  ASSERT_FALSE(InitializeNativeTargetAsmParser());
  ohm::LocationSections L;
  Bytes Object;
  std::vector<std::string> Key;
  ASSERT_TRUE(
      buildLocations(summaries(1, "Short", true), L, Key, Object, false));
  EXPECT_TRUE(L.definitions().empty());
}

TEST(OhmTraitImports, MovedLocationsMatchFreshELF) {
  ASSERT_FALSE(InitializeNativeTargetAsmParser());
  ohm::LocationSections Old, New, Changed;
  Bytes A, B, C;
  std::vector<std::string> KA, KB, KC;
  ASSERT_TRUE(buildLocations(locations(1, 9), Old, KA, A, true));
  ASSERT_TRUE(buildLocations(locations(260, 9), New, KB, B, true));
  ASSERT_EQ(KA, KB);
  ASSERT_NE(A, B);
  std::string Cached(A.begin(), A.end());
  ASSERT_TRUE(New.restore(Cached));
  EXPECT_EQ(Cached, std::string(B.begin(), B.end()));

  ASSERT_TRUE(buildLocations(locations(260, 10), Changed, KC, C, true));
  EXPECT_NE(KB, KC);
}

TEST(OhmTraitImports, ReturnedLineOnlyLocationMovesIndependently) {
  ASSERT_FALSE(InitializeNativeTargetAsmParser());
  auto ir = [](StringRef Byte) {
    return locations(1, 9) +
           "@bare = private unnamed_addr constant [4 x i8] c\"a.rs\", align 1\n"
           "@r = private unnamed_addr constant <{ ptr, [12 x i8], [4 x i8] }> "
           "<{ ptr @bare, [12 x i8] c\"\\04\\00\\00\\00\\00\\00\\00\\00\\" +
           Byte.str() + "\\00\\00\\00\", [4 x i8] undef }>, align 8\n"
           "define ptr @location() { ret ptr @r }\n";
  };
  ohm::LocationSections Old, New;
  Bytes A, B;
  std::vector<std::string> KA, KB;
  ASSERT_TRUE(buildLocations(ir("01"), Old, KA, A, false));
  ASSERT_TRUE(buildLocations(ir("80"), New, KB, B, false));
  ASSERT_EQ(KA, KB);
  ASSERT_NE(A, B);
  std::string Cached(A.begin(), A.end());
  ASSERT_TRUE(New.restore(Cached));
  EXPECT_EQ(Cached, std::string(B.begin(), B.end()));
}

TEST(OhmTraitImports, MoveOneLocationOutsideLargestGroup) {
  ASSERT_FALSE(InitializeNativeTargetAsmParser());
  auto ir = [](StringRef File, StringRef Byte) {
    return locations(1, 9) +
           "@second = private unnamed_addr constant [5 x i8] c\"" +
           File.str() +
           "\\00\", align 1\n"
           "@s = private unnamed_addr constant <{ ptr, [16 x i8] }> "
           "<{ ptr @second, [16 x i8] c\"\\04\\00\\00\\00\\00\\00\\00\\00\\" +
           Byte.str() + "\\00\\00\\00\\05\\00\\00\\00\" }>, align 8\n"
           "define void @other_file() {\ncall void @_Rcallee(ptr @s)\n"
           "ret void\n}\n";
  };
  ohm::LocationSections Old, New, Renamed;
  Bytes A, B, C;
  std::vector<std::string> KA, KB, KC;
  ASSERT_TRUE(buildLocations(ir("b.rs", "01"), Old, KA, A, false));
  ASSERT_TRUE(buildLocations(ir("b.rs", "02"), New, KB, B, false));
  ASSERT_EQ(KA, KB);
  ASSERT_NE(A, B);
  std::string Cached(A.begin(), A.end());
  ASSERT_TRUE(New.restore(Cached));
  EXPECT_EQ(Cached, std::string(B.begin(), B.end()));
  ASSERT_TRUE(buildLocations(ir("c.rs", "02"), Renamed, KC, C, false));
  EXPECT_NE(KB, KC);
}

TEST(OhmTraitImports, LeavesSharedPathsAndReservedSymbolsAlone) {
  for (auto Extra : {"@other_use = global ptr @file\n",
                     "@\"\\01.Lohm.loc.7\" = external global i8\n"}) {
    LLVMContext C;
    auto M = read(C, locations(1, 9) + Extra);
    ASSERT_TRUE(M);
    ohm::LocationSections L;
    L.prepare(*M, CodeModel::Small, [](StringRef) { ADD_FAILURE(); }, true);
    EXPECT_TRUE(L.definitions().empty());
    EXPECT_TRUE(M->getNamedGlobal("loc0")->hasInitializer());
  }
}

TEST(OhmTraitImports, RespectsPerGlobalCodeModels) {
  for (auto Name : {"file", "loc0"}) {
    LLVMContext C;
    auto M = read(C, locations(1, 9));
    ASSERT_TRUE(M);
    M->getNamedGlobal(Name)->setCodeModel(CodeModel::Large);
    ohm::LocationSections L;
    L.prepare(*M, CodeModel::Small, [](StringRef) { ADD_FAILURE(); }, true);
    EXPECT_TRUE(L.definitions().empty());
    EXPECT_TRUE(M->getNamedGlobal("loc0")->hasInitializer());
  }
}

static bool snapshot(StringRef IR, Bytes &Key, Bytes &Manifest) {
  LLVMContext Context;
  auto M = read(Context, IR);
  return M && ohm::writeTraitImportSignature(*M, Key, Manifest);
}
static StringRef bytes(ArrayRef<char> Data) {
  return StringRef(Data.data(), Data.size());
}
static bool rebind(ArrayRef<char> Input, StringLiteral Old,
                   StringLiteral Current, Bytes &Out) {
  Bytes Key, Manifest, NewKey, NewManifest;
  return snapshot(source(Old), Key, Manifest) &&
         snapshot(source(Current), NewKey, NewManifest) &&
         ohm::rebindTraitImports(bytes(Input), bytes(Manifest),
                                 bytes(NewManifest), Out);
}

static std::string helperIR(StringRef Word, bool Inlined = false) {
  auto Helper =
      ("_RNvMs_NtNtCs1_5types3map5extraNtB6_4Item11check_" + Word).str();
  auto Import = ("_RNvMs_NtCs1_5types3mapNtB4_4Item8is_" + Word).str();
  auto Data = "_RNvNtCs1_5types3map10RULE_" + Word.upper();
  auto IR = withLines(Helper, 80, 'a');
  auto Call = "  %v = call i32 @" + Helper + "(), !dbg !7";
  auto Body =
      (Twine("  %v = call i32 @") + Import + "(), !dbg !17\n"
       "  %w = call i32 @consume(ptr @" + Data + "), !dbg !18\n"
       "  %sum = add i32 %v, %w, !dbg !18").str();
  if (Inlined) {
    IR.replace(IR.find(Call), Call.size(), Body);
    IR.replace(IR.find("ret i32 %v"), 10, "ret i32 %sum");
  }
  std::string Header =
      (Twine("@") + Data + " = external hidden global i32\n"
       "declare i32 @consume(ptr readonly)\n"
       "declare hidden i32 @" + Import + "()\n").str();
  if (!Inlined)
    Header += "define internal i32 @" + Helper +
              "() unnamed_addr !dbg !12 {\n" + Body +
              "\n  ret i32 %sum, !dbg !18\n}\n";
  std::string Decl = "declare i32 @" + Helper + "()";
  IR.replace(IR.find(Decl), Decl.size(), Header);
  StringRef At = Inlined ? ", inlinedAt: !7" : "";
  return (IR + "!12 = distinct !DISubprogram(name: \"check_" + Word +
          "\", linkageName: \"" + Helper + "\", scope: !3, file: !3, "
          "line: 30, type: !5, scopeLine: 30, spFlags: DISPFlagLocalToUnit | "
          "DISPFlagDefinition | DISPFlagOptimized, unit: !0)\n"
          "!17 = !DILocation(line: 31, column: 3, scope: !12" + At + ")\n"
          "!18 = !DILocation(line: 32, column: 3, scope: !12" + At + ")\n")
      .str();
}

TEST(OhmTraitImports, RequiresExclusiveLocalMethodNames) {
  Bytes First, Second;
  ASSERT_TRUE(signature(helperIR("state"), First));
  ASSERT_TRUE(signature(helperIR("value"), Second));
  EXPECT_EQ(First, Second);
  Bytes SharedState, SharedValue, UnpairedState, UnpairedValue;
  for (StringRef Word : {"state", "value"}) {
    auto &SharedKey = Word == "state" ? SharedState : SharedValue;
    auto &UnpairedKey = Word == "state" ? UnpairedState : UnpairedValue;
    std::string Shared =
        (helperIR(Word) + "!other = !{!21}\n!21 = !{!\"check_" + Word + "\"}\n")
            .str();
    ASSERT_TRUE(signature(Shared, SharedKey));

    auto IR = helperIR(Word);
    auto Static = "RULE_" + Word.upper();
    while (IR.find(Static) != std::string::npos)
      IR.replace(IR.find(Static), Static.size(), "RULE_OTHER");
    ASSERT_TRUE(signature(IR, UnpairedKey));

    IR = helperIR(Word);
    while (IR.find("11check_") != std::string::npos)
      IR.replace(IR.find("11check_"), 8, "11write_");
    IR.replace(IR.find("\"check_"), 7, "\"write_");
    Bytes Other;
    ASSERT_TRUE(signature(IR, Other));
    EXPECT_NE(First, Other);
  }
  EXPECT_NE(SharedState, SharedValue);
  EXPECT_NE(UnpairedState, UnpairedValue);
}

TEST(OhmTraitImports, RequiresFullyInlinedLocalMethod) {
  Bytes Key, Old, AfterKey, Next, Retained, Before, After, Out;
  ASSERT_TRUE(snapshot(helperIR("state"), Key, Old));
  ASSERT_TRUE(snapshot(helperIR("value"), AfterKey, Next));
  ASSERT_EQ(Key, AfterKey);
  ASSERT_TRUE(emit(helperIR("state"), Retained));
  EXPECT_FALSE(ohm::rebindTraitImports(bytes(Retained), bytes(Old),
                                       bytes(Next), Out));
  ASSERT_TRUE(emit(helperIR("state", true), Before));
  ASSERT_TRUE(emit(helperIR("value", true), After));
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(Before), bytes(Old), bytes(Next),
                                     Out));
  EXPECT_EQ(Out, After);
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(After), bytes(Next), bytes(Old),
                                     Out));
  EXPECT_EQ(Out, Before);
  Bytes Wrong = Next;
  auto Pos = bytes(Wrong).find(".helper.");
  ASSERT_NE(Pos, StringRef::npos);
  Wrong[Pos] = '!';
  EXPECT_FALSE(ohm::rebindTraitImports(bytes(Before), bytes(Old), bytes(Wrong),
                                       Out));
  Wrong = Next;
  Pos = bytes(Wrong).find("check_value");
  ASSERT_NE(Pos, StringRef::npos);
  Wrong[Pos + 6] = 'b';
  EXPECT_FALSE(ohm::rebindTraitImports(bytes(Before), bytes(Old), bytes(Wrong),
                                       Out));

  Pos = bytes(Before).find("check_state");
  ASSERT_NE(Pos, StringRef::npos);
  ASSERT_LT(Pos + 11, Before.size());
  Before[Pos + 11] = '!';
  EXPECT_FALSE(ohm::rebindTraitImports(bytes(Before), bytes(Old), bytes(Next),
                                       Out));
}

static std::string withAccessor(char Line, StringRef Store = "") {
  auto IR = withLines(Name, 80, 'a');
  IR += R"(
@anon.0 = private unnamed_addr constant [6 x i8] c"src.rs", align 1
@anon.1 = private unnamed_addr constant <{ ptr, [12 x i8], [4 x i8] }> <{ ptr @anon.0, [12 x i8] c"\06\00\00\00\00\00\00\00A\00\00\00", [4 x i8] undef }>, align 8
@table = private unnamed_addr constant <{ ptr }> <{ ptr @_Rgetter }>, align 8
@global = internal global ptr null
declare noalias ptr @_Rallocate(i64)
define internal ptr @_Rgetter() unnamed_addr {
  ret ptr @anon.1
}
define ptr @_Rmaker() {
  %slot = alloca ptr
  %owner = call ptr @_Rallocate(i64 8)
  store ptr %owner, ptr %slot
  %addr = load ptr, ptr %slot
  store ptr @table, ptr %addr
  ret ptr %addr
}
)";
  IR[IR.find(R"(A\00\00\00)")] = Line;
  IR.insert(IR.find("  ret ptr %addr"), Store.str());
  return IR;
}

TEST(OhmTraitImports, BindsOnlyTheCompleteGetter) {
  auto Before = withAccessor('A');
  auto After = withAccessor('B');
  Bytes Key, Old, NextKey, Next, Object, Fresh, Out;
  ASSERT_TRUE(snapshot(Before, Key, Old));
  ASSERT_TRUE(snapshot(After, NextKey, Next));
  ASSERT_EQ(Key, NextKey);
  ASSERT_NE(Old, Next);
  ASSERT_TRUE(emit(Before, Object, true, true));
  ASSERT_TRUE(emit(After, Fresh, true, true));
  ASSERT_NE(Object, Fresh);
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(Object), bytes(Old), bytes(Next),
                                      Out));
  EXPECT_EQ(Fresh, Out);
  Out.clear();
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(Fresh), bytes(Next), bytes(Old),
                                      Out));
  EXPECT_EQ(Object, Out);

  Bytes Flat;
  ASSERT_TRUE(emit(Before, Flat, true));
  EXPECT_FALSE(ohm::rebindTraitImports(bytes(Flat), bytes(Old), bytes(Next),
                                       Out));
  auto Pos = bytes(Object).find(StringRef("\x48\x8d\x05\0\0\0\0\xc3", 8));
  ASSERT_NE(Pos, StringRef::npos);
  Object[Pos + 7] = '\0';
  EXPECT_FALSE(ohm::rebindTraitImports(bytes(Object), bytes(Old), bytes(Next),
                                       Out));
}

TEST(OhmTraitImports, ChecksManyMovedTailsInOneScan) {
  auto Example = [](char First) {
    auto IR = withAccessor(First);
    for (unsigned I = 1; I != 16; ++I) {
      auto Item = withAccessor(First + I);
      Item.erase(0, Item.find("@anon.1 ="));
      auto Begin = Item.find("@global =");
      Item.erase(Begin, Item.find("define internal ptr") - Begin);
      for (std::string Name : {"@anon.1", "@table", "@_Rgetter", "@_Rmaker"}) {
        size_t Pos = 0;
        while ((Pos = Item.find(Name, Pos)) != std::string::npos) {
          Pos += Name.size();
          Item.insert(Pos++, 1, 'a' + I);
        }
      }
      IR += Item;
    }
    return IR + "@pad = constant [4194304 x i8] zeroinitializer, align 8\n";
  };
  auto Before = Example('A');
  auto After = Example('a');
  Bytes Key, Old, NextKey, Next, Object, Fresh, Out;
  ASSERT_TRUE(snapshot(Before, Key, Old));
  ASSERT_TRUE(snapshot(After, NextKey, Next));
  ASSERT_EQ(Key, NextKey);
  ASSERT_TRUE(emit(Before, Object, true, true));
  ASSERT_TRUE(emit(After, Fresh, true, true));
  ASSERT_GT(Object.size(), (64u << 20) / 16);
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(Object), bytes(Old), bytes(Next),
                                      Out));
  EXPECT_EQ(Out, Fresh);

  // Even unaligned matches in unrelated data can invalidate the proof.
  auto Pad = bytes(Object).find(std::string(4096, '\0'));
  ASSERT_NE(Pad, StringRef::npos);
  Pad += 127;
  for (char Line : {'A', 'a'}) {
    Object[Pad] = 6;
    Object[Pad + 8] = Line;
    EXPECT_FALSE(ohm::rebindTraitImports(bytes(Object), bytes(Old), bytes(Next),
                                         Out));
  }
}

TEST(OhmTraitImports, KeepsPotentiallyFoldedAccessorLinesExact) {
  for (StringRef Extra : {
           "  store ptr %addr, ptr @global\n",
           "  %f = load ptr, ptr @table\n  %x = call ptr %f()\n",
           "  %f = load ptr, ptr %addr\n  %g = load ptr, ptr %f\n"
           "  %x = call ptr %g()\n",
           "  call void @_Rpublish(ptr %addr)\n"}) {
    Bytes Before, After;
    auto Example = [&](char Line) {
      return withAccessor(Line, Extra) +
             "define internal void @_Rpublish(ptr %p) {\n"
             "  store ptr %p, ptr @global\n  ret void\n}\n";
    };
    ASSERT_TRUE(signature(Example('A'), Before));
    ASSERT_TRUE(signature(Example('B'), After));
    EXPECT_NE(Before, After);
  }
  Bytes Before, After;
  auto Alias = [](char Line) {
    auto IR = withAccessor(Line);
    constexpr StringLiteral Alloc("declare noalias ptr @_Rallocate(i64)");
    IR.replace(IR.find(Alloc.str()), Alloc.size(),
               "define internal ptr @_Rallocate(i64 %n) { ret ptr @global }");
    return IR;
  };
  ASSERT_TRUE(signature(Alias('A'), Before));
  ASSERT_TRUE(signature(Alias('B'), After));
  EXPECT_NE(Before, After);
}

static std::string withStatic(StringRef Symbol, unsigned Open,
                              unsigned CallColumn = 4) {
  auto IR = withLines("consume", 80, 'a');
  StringRef Old = "declare i32 @consume()";
  IR.replace(IR.find(Old.str()), Old.size(),
             ("@" + Symbol + " = external hidden global i32\n"
              "declare i32 @consume(ptr readonly)").str());
  Old = "call i32 @consume()";
  IR.replace(IR.find(Old.str()), Old.size(),
             ("call i32 @consume(ptr readonly @" + Symbol + ")").str());
  Old = "line: 80, column: 1, scope: !4";
  IR.replace(IR.find(Old.str()), Old.size(),
             ("line: 80, column: " + Twine(CallColumn) + ", scope: !9").str());
  IR += ("!9 = distinct !DILexicalBlock(scope: !4, file: !3, line: 80, "
         "column: " + Twine(Open) + ")\n").str();
  return IR;
}

constexpr StringLiteral OldStatic("_RNvNtCs1_5types5rules7OLD_KEY");
constexpr StringLiteral NewStatic("_RNvNtCs1_5types5rules3NEW");

TEST(OhmTraitImports, RebindsDirectStaticArgumentsAndPreservesLocations) {
  auto Old = withStatic(OldStatic, 40);
  auto New = withStatic(NewStatic, 36);
  Bytes Before, Fresh, Rebound, Key, NewKey, Manifest, NewManifest;
  ASSERT_TRUE(snapshot(Old, Key, Manifest));
  ASSERT_TRUE(snapshot(New, NewKey, NewManifest));
  EXPECT_EQ(Key, NewKey);
  ASSERT_TRUE(emit(Old, Before));
  ASSERT_TRUE(emit(New, Fresh));
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(Before), bytes(Manifest),
                                      bytes(NewManifest), Rebound));
  EXPECT_EQ(Fresh, Rebound);
  Rebound.clear();
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(Fresh), bytes(NewManifest),
                                      bytes(Manifest), Rebound));
  EXPECT_EQ(Before, Rebound);
  Bytes Changed, Other;
  ASSERT_TRUE(signature(withStatic(NewStatic, 36, 8), Changed));
  EXPECT_NE(Key, Changed);
  ASSERT_TRUE(signature(withStatic("_RNvNtCs2_5types5rules3NEW", 36), Other));
  EXPECT_NE(Key, Other);
}

TEST(OhmTraitImports, RefusesEscapingAndAmbiguousDataSymbols) {
  auto Old = withStatic(OldStatic, 40);
  Bytes Key;
  EXPECT_FALSE(signature(Old + ("@ptr = constant ptr @" + OldStatic + "\n").str(),
                         Key));
  EXPECT_FALSE(signature(Old + ("@\"\\01" + OldStatic +
                                "\" = external global i32\n").str(), Key));
  std::string Hidden = "external hidden";
  Old.replace(Old.find(Hidden), Hidden.size(), "external");
  EXPECT_FALSE(signature(Old, Key));
}

TEST(OhmTraitImports, KeepsColumnsUsedByLocationMerging) {
  auto Nested = [](StringRef Symbol, unsigned Column) {
    auto IR = withStatic(Symbol, Column);
    std::string Scope = "line: 80, column: 4, scope: !9";
    IR.replace(IR.find(Scope), Scope.size(), "line: 80, column: 4, scope: !11");
    IR += "!10 = !DIFile(filename: \"macro.rs\", directory: \"/test\")\n"
          "!11 = distinct !DILexicalBlock(scope: !9, file: !10, line: 1, "
          "column: 1)\n";
    return IR;
  };
  Bytes Old, New, Collision, Unique;
  ASSERT_TRUE(signature(Nested(OldStatic, 40), Old));
  ASSERT_TRUE(signature(Nested(NewStatic, 36), New));
  EXPECT_NE(Old, New);
  ASSERT_TRUE(signature(withStatic(OldStatic, 40, 40), Collision));
  ASSERT_TRUE(signature(withStatic(NewStatic, 36, 40), Unique));
  EXPECT_NE(Collision, Unique);
}

TEST(OhmTraitImports, ChecksLexicalColumnsAcrossUnrelatedLineEdits) {
  auto Input = [](unsigned Column, unsigned Line, char Checksum) {
    auto IR = withStatic(OldStatic, Column);
    IR += ("define i32 @other() !dbg !11 {\n"
           "  ret i32 0, !dbg !12\n}\n"
           "!10 = !DIFile(filename: \"other.rs\", directory: \"/test\", "
           "checksumkind: CSK_MD5, checksum: \"" +
           std::string(32, Checksum) +
           "\")\n"
           "!11 = distinct !DISubprogram(name: \"other\", scope: !10, file: !10, "
           "line: 1, type: !5, scopeLine: 1, spFlags: DISPFlagDefinition | "
           "DISPFlagOptimized, unit: !0)\n"
           "!12 = !DILocation(line: " +
           Twine(Line) + ", column: 40, scope: !11)\n").str();
    return IR;
  };
  // The instruction in other.rs shares 80:40 with the lexical block in
  // lib.rs before the edit. Its line moves, but the brace stays at 80:40.
  auto Old = Input(40, 80, 'c');
  auto New = Input(40, 90, 'b');
  Bytes Key, NewKey, OldProof, NewProof, Before, Fresh, Result;
  ASSERT_TRUE(snapshot(Old, Key, OldProof));
  ASSERT_TRUE(snapshot(New, NewKey, NewProof));
  ASSERT_EQ(Key, NewKey);
  ASSERT_TRUE(emit(Old, Before));
  ASSERT_TRUE(emit(New, Fresh));
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(Before), bytes(OldProof),
                                      bytes(NewProof), Result));
  EXPECT_EQ(Result, Fresh);
  Result.clear();
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(Fresh), bytes(NewProof),
                                      bytes(OldProof), Result));
  EXPECT_EQ(Result, Before);

  // Lookup also finds a donor when the column changes, but a collision in
  // either input must still prevent reuse, even across files.
  auto Moved = Input(36, 90, 'b');
  Bytes MovedKey, MovedProof, Changed;
  ASSERT_TRUE(snapshot(Moved, MovedKey, MovedProof));
  ASSERT_EQ(Key, MovedKey);
  ASSERT_TRUE(emit(Moved, Changed));
  Result.clear();
  EXPECT_FALSE(ohm::rebindTraitImports(bytes(Before), bytes(OldProof),
                                       bytes(MovedProof), Result));
  Result.clear();
  EXPECT_FALSE(ohm::rebindTraitImports(bytes(Changed), bytes(MovedProof),
                                       bytes(OldProof), Result));
}

TEST(OhmTraitImports, RejectsOverlappingOrNonAddressRelocations) {
  auto Old = withStatic(OldStatic, 40);
  auto New = withStatic(NewStatic, 36);
  Bytes Before, Key, NewKey, Manifest, NewManifest;
  ASSERT_TRUE(snapshot(Old, Key, Manifest));
  ASSERT_TRUE(snapshot(New, NewKey, NewManifest));
  ASSERT_TRUE(emit(Old, Before));
  auto Accept = [&](const Bytes &Object) {
    Bytes Result;
    return ohm::rebindTraitImports(bytes(Object), bytes(Manifest),
                                    bytes(NewManifest), Result);
  };
  ASSERT_TRUE(Accept(Before));
  using Header = object::ELF64LE::Ehdr;
  using Section = object::ELF64LE::Shdr;
  using Relocation = object::ELF64LE::Rela;
  Header H;
  memcpy(&H, Before.data(), sizeof(H));
  SmallVector<Section> Sec(H.e_shnum);
  memcpy(Sec.data(), Before.data() + H.e_shoff, Sec.size() * sizeof(Section));
  for (const Section &S : Sec) {
    if (S.sh_type != ELF::SHT_RELA || S.sh_size != 2 * sizeof(Relocation) ||
        !(Sec[S.sh_info].sh_flags & ELF::SHF_EXECINSTR))
      continue;
    Relocation R[2];
    memcpy(R, Before.data() + S.sh_offset, sizeof(R));
    ASSERT_EQ(R[0].getType(false), ELF::R_X86_64_PC32);
    ASSERT_GE(R[0].r_offset, 3u);
    auto Code = Sec[S.sh_info].sh_offset + R[0].r_offset;
    Bytes Changed = Before;
    Changed[Code - 2] = 0;
    EXPECT_FALSE(Accept(Changed));
    Changed = Before;
    Changed[Code + 2] = 1;
    EXPECT_FALSE(Accept(Changed));
    Changed = Before;
    R[1].r_offset = R[0].r_offset + 3;
    memcpy(Changed.data() + S.sh_offset, R, sizeof(R));
    EXPECT_FALSE(Accept(Changed));
    return;
  }
  FAIL() << "Missing address and call relocation pair";
}

TEST(OhmTraitImports, RecognizesAdjacentGOTDisplacements) {
  auto Pair = [](StringRef Name) {
    auto IR = withStatic(Name, 40);
    IR.insert(IR.find("%v = call"), "call void @previous()\n  ");
    return IR + "declare void @previous() nonlazybind\n";
  };
  auto Old = Pair(OldStatic);
  Bytes Before, Key, NewKey, Manifest, NewManifest;
  ASSERT_TRUE(snapshot(Old, Key, Manifest));
  ASSERT_TRUE(snapshot(Pair(NewStatic), NewKey, NewManifest));
  ASSERT_EQ(Key, NewKey);
  ASSERT_TRUE(emit(Old, Before));
  using Header = object::ELF64LE::Ehdr;
  using Section = object::ELF64LE::Shdr;
  using Relocation = object::ELF64LE::Rela;
  Header H;
  memcpy(&H, Before.data(), sizeof(H));
  SmallVector<Section> Sec(H.e_shnum);
  memcpy(Sec.data(), Before.data() + H.e_shoff, Sec.size() * sizeof(Section));
  for (const Section &S : Sec) {
    if (S.sh_type != ELF::SHT_RELA || S.sh_size != 3 * sizeof(Relocation) ||
        !(Sec[S.sh_info].sh_flags & ELF::SHF_EXECINSTR))
      continue;
    Relocation R[3];
    memcpy(R, Before.data() + S.sh_offset, sizeof(R));
    ASSERT_EQ(R[1].getType(false), ELF::R_X86_64_PC32);
    ASSERT_EQ(R[1].r_offset - R[0].r_offset, 7u);
    for (unsigned Type : {ELF::R_X86_64_GOTPCREL, ELF::R_X86_64_GOTPCRELX,
                          ELF::R_X86_64_REX_GOTPCRELX}) {
      R[0].setType(Type, false);
      for (unsigned Overlap : {0u, 1u}) {
        R[0].r_offset = R[1].r_offset - 7 + Overlap;
        Bytes Object = Before, Result;
        memcpy(Object.data() + S.sh_offset, R, sizeof(R));
        EXPECT_EQ(ohm::rebindTraitImports(bytes(Object), bytes(Manifest),
                                          bytes(NewManifest), Result),
                  Overlap == 0);
      }
    }
    return;
  }
  FAIL() << "Missing adjacent call and address relocations";
}

static std::string withCaller(bool Moved, bool Split = false) {
  auto IR = withLines("consume", 80, Moved ? 'b' : 'a');
  std::string Text =
      ("@" + (Moved ? NewStatic : OldStatic) +
       " = external hidden global i32\n"
       "@path = private unnamed_addr constant [7 x i8] c\"lib.rs\\00\", align "
       "1\n"
       "@anon.1 = private unnamed_addr constant <{ptr, [16 x i8]}> "
       "<{ptr @path, [16 x i8] c\"\\06\\00\\00\\00\\00\\00\\00\\00" +
       (Moved ? "\\5D" : "\\5B") +
       "\\00\\00\\00\\07\\00\\00\\00\"}>, align 8\n"
       "declare void @consume(ptr sret(i64), ptr readonly)\n"
       "declare i32 @_Routput(ptr readonly)\n"
       "define i32 @caller() !dbg !4 {\n"
       "  %buf = alloca i64, align 8\n"
       "  call void @consume(ptr sret(i64) %buf, ptr readonly @" +
       (Moved ? NewStatic : OldStatic) +
       "), !dbg !10\n"
       "  %v = load i64, ptr %buf, align 8, !dbg !11\n"
       "  %test = icmp eq i64 %v, 0, !dbg !11\n"
       "  br i1 %test, label %yes, label %no, !dbg !12\n"
       "yes:\n"
       "  %r = call i32 @_Routput(ptr readonly @anon.1), !dbg !13\n"
       "  ret i32 %r, !dbg !14\n"
       "no:\n"
       "  ret i32 1, !dbg !14\n}\n")
          .str();
  auto Begin = IR.find("declare");
  IR.replace(Begin, IR.find("!llvm.dbg.cu") - Begin, Text);
  unsigned Line = Split ? 81 : 80;
  return (IR + "!9 = distinct !DILexicalBlock(scope: !4, file: !3, line: " +
          Twine(Split ? 82 : 80) +
          ", column: 63)\n"
          "!10 = !DILocation(line: " +
          Twine(Line) + ", column: " + Twine(Split ? 30 : 39) +
          ", scope: !9)\n"
          "!11 = !DILocation(line: " +
          Twine(Line) + ", column: " + Twine(Split ? 22 : 31) +
          ", scope: !9)\n"
          "!12 = !DILocation(line: 80, column: 7, scope: !9)\n"
          "!13 = !DILocation(line: 80, column: 9, scope: !9)\n"
          "!14 = !DILocation(line: " +
          Twine(Moved ? 93 : 91) + ", column: 7, scope: !9)\n")
      .str();
}

TEST(OhmTraitImports, RebindsCallerWithoutSplittingSharedRows) {
  auto Example = [](bool Moved, bool Match) {
    std::string IR = withCaller(Moved);
    // The branch shares the aggregate call location. It cannot be split,
    // but the unrelated caller record has its own exact source coordinate.
    auto Branch = IR.find("!dbg !12");
    IR.replace(Branch, 8, "!dbg !10");
    if (Match)
      IR.replace(IR.find("!dbg !13"), 8, "!dbg !14");
    return IR;
  };
  auto Old = Example(false, true);
  auto New = Example(true, true);
  Bytes Before, Fresh, Output, Key, NewKey, Manifest, NewManifest;
  ASSERT_TRUE(snapshot(Old, Key, Manifest));
  ASSERT_TRUE(snapshot(New, NewKey, NewManifest));
  ASSERT_EQ(Key, NewKey);
  ASSERT_TRUE(emit(Old, Before, true));
  ASSERT_TRUE(emit(New, Fresh, true));
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(Before), bytes(Manifest),
                                      bytes(NewManifest), Output));
  EXPECT_EQ(Output, Fresh);

  Bytes Wrong, Other;
  ASSERT_TRUE(snapshot(Example(false, false), Wrong, Manifest));
  ASSERT_TRUE(snapshot(Example(true, false), Other, NewManifest));
  EXPECT_NE(Wrong, Other);
}

TEST(OhmTraitImports, RelocatesOnlyVerifiedCallerRecords) {
  auto Old = withCaller(false);
  auto New = withCaller(true);
  Bytes Before, Fresh, Output, Key, NewKey, Manifest, NewManifest;
  ASSERT_TRUE(snapshot(Old, Key, Manifest));
  ASSERT_TRUE(snapshot(New, NewKey, NewManifest));
  ASSERT_EQ(Key, NewKey);
  ASSERT_TRUE(emit(Old, Before, true));
  ASSERT_TRUE(emit(New, Fresh, true));
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(Before), bytes(Manifest),
                                      bytes(NewManifest), Output));
  EXPECT_EQ(Output, Fresh);
  auto Record = bytes(Before).find(
      StringRef("\x06\0\0\0\0\0\0\0\x5b\0\0\0\x07\0\0\0", 16));
  ASSERT_NE(Record, StringRef::npos);
  for (unsigned Offset : {0u, 8u, 12u}) {
    auto Corrupt = Before;
    Corrupt[Record + Offset] ^= 1;
    EXPECT_FALSE(ohm::rebindTraitImports(bytes(Corrupt), bytes(Manifest),
                                         bytes(NewManifest), Output));
  }
}

TEST(OhmTraitImports, RejectsRetainedUnusedCallerRecords) {
  auto Unused = [](bool Moved) {
    std::string IR = withCaller(Moved);
    StringRef Decl = "declare i32 @_Routput(ptr readonly)";
    IR.replace(IR.find(Decl.str()), Decl.size(),
               "define internal i32 @_Routput(ptr readonly %unused) "
               "noinline optnone { ret i32 9 }");
    return IR;
  };
  auto Old = Unused(false);
  auto New = Unused(true);
  Bytes Before, Fresh, Output, Key, NewKey, Manifest, NewManifest;
  ASSERT_TRUE(snapshot(Old, Key, Manifest));
  ASSERT_TRUE(snapshot(New, NewKey, NewManifest));
  ASSERT_EQ(Key, NewKey);
  ASSERT_TRUE(emit(Old, Before));
  ASSERT_TRUE(emit(New, Fresh));
  ASSERT_NE(Before, Fresh);
  ASSERT_NE(bytes(Before).find(
                StringRef("\x06\0\0\0\0\0\0\0\x5b\0\0\0\x07\0\0\0", 16)),
            StringRef::npos);
  EXPECT_FALSE(ohm::rebindTraitImports(bytes(Before), bytes(Manifest),
                                       bytes(NewManifest), Output));
}

TEST(OhmTraitImports, RefusesReadOrAliasedCallerLocations) {
  auto Escape = [](bool Changed) {
    return withCaller(Changed) + "@escape = constant ptr @anon.1\n";
  };
  Bytes A, B;
  ASSERT_TRUE(signature(Escape(false), A));
  ASSERT_TRUE(signature(Escape(true), B));
  EXPECT_NE(A, B);
}

TEST(OhmTraitImports, DistinguishesContinuationBranches) {
  Bytes A, B, C;
  auto Split = withCaller(true, true);
  ASSERT_TRUE(signature(withCaller(false), A));
  ASSERT_TRUE(signature(Split, B));
  EXPECT_EQ(A, B);
  auto Pos = Split.find("label %no, !dbg !12");
  ASSERT_NE(Pos, std::string::npos);
  Split.replace(Pos, 19, "label %no, !dbg !11");
  ASSERT_TRUE(signature(Split, C));
  EXPECT_NE(A, C);
}

TEST(OhmTraitImports, PreservesExactCallerRecordsForOtherOwners) {
  for (StringRef Extra :
       {"@alias = constant ptr @path\n",
        "@twin = private unnamed_addr constant [7 x i8] c\"lib.rs\\00\", align "
        "1\n",
        "@opaque = private unnamed_addr constant { ptr, i64, i32, i32 } "
        "{ ptr @path, i64 6, i32 91, i32 7 }, align 8\n"}) {
    Bytes A, B, Exact;
    std::string Before = withCaller(false);
    ASSERT_TRUE(signature(Before + Extra.str(), A));
    ASSERT_TRUE(signature(withCaller(true) + Extra.str(), B));
    EXPECT_NE(A, B);
    Before.replace(Before.find(OldStatic.str()), OldStatic.size(),
                   NewStatic.str());
    Before.replace(Before.find(OldStatic.str()), OldStatic.size(),
                   NewStatic.str());
    ASSERT_TRUE(signature(Before + Extra.str(), Exact));
    EXPECT_EQ(A, Exact);
  }
}

TEST(OhmTraitImports, RebasesLinesWithEmptyImportRoster) {
  auto Capture = [](StringRef IR, Bytes &Manifest) {
    LLVMContext C;
    auto M = read(C, IR);
    Bytes Key;
    return M && ohm::writeTraitImportSignature(
                    *M, Key, Manifest, [](StringRef) { return true; });
  };
  auto Old = withLines("ordinary", 80, 'a');
  auto New = withLines("ordinary", 82, 'b');
  Bytes Before, Fresh, Rebound, Manifest, NewManifest;
  ASSERT_TRUE(emit(Old, Before));
  ASSERT_TRUE(emit(New, Fresh));
  ASSERT_TRUE(Capture(Old, Manifest));
  ASSERT_TRUE(Capture(New, NewManifest));
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(Before), bytes(Manifest),
                                      bytes(NewManifest), Rebound));
  EXPECT_EQ(Fresh, Rebound);
  Bytes SameChecksum;
  ASSERT_TRUE(Capture(withLines("ordinary", 82, 'a'), SameChecksum));
  EXPECT_FALSE(ohm::rebindTraitImports(bytes(Before), bytes(Manifest),
                                       bytes(SameChecksum), Rebound));
}

TEST(OhmTraitImports, RebindsAfterInterveningLineEdits) {
  Bytes Before, Fresh, Rebound, Key, NewKey, Manifest, NewManifest;
  auto Old = withLines(Name, 80, 'a');
  auto New = withLines(Longer, 82, 'b');
  ASSERT_TRUE(emit(Old, Before));
  ASSERT_TRUE(emit(New, Fresh));
  ASSERT_TRUE(snapshot(Old, Key, Manifest));
  ASSERT_TRUE(snapshot(New, NewKey, NewManifest));
  ASSERT_EQ(Key, NewKey);
  ASSERT_TRUE(ohm::rebindTraitImports(bytes(Before), bytes(Manifest),
                                      bytes(NewManifest), Rebound));
  EXPECT_EQ(Fresh, Rebound);
  EXPECT_FALSE(ohm::rebindTraitImports(bytes(Before), bytes(Manifest),
                                       bytes(NewManifest).take_front(15),
                                       Rebound));
  Bytes SameKey, SameChecksum;
  ASSERT_TRUE(snapshot(withLines(Longer, 82, 'a'), SameKey, SameChecksum));
  EXPECT_FALSE(ohm::rebindTraitImports(bytes(Before), bytes(Manifest),
                                       bytes(SameChecksum), Rebound));
}
TEST(OhmTraitImports, MatchesFreshELFWhenProviderGrowsAndShrinks) {
  Bytes Before, After, Rebound;
  ASSERT_TRUE(emit(source(Name), Before));
  ASSERT_TRUE(emit(source(Longer), After));
  ASSERT_TRUE(rebind(Before, Name, Longer, Rebound));
  EXPECT_EQ(Rebound, After);
  ASSERT_TRUE(rebind(After, Longer, Name, Rebound));
  EXPECT_EQ(Rebound, Before);
}

TEST(OhmTraitImports, RebindsInherentImplInBothDirections) {
  Bytes Before, After, Rebound;
  ASSERT_TRUE(emit(source(FirstImpl), Before));
  ASSERT_TRUE(emit(source(LaterImpl), After));
  ASSERT_TRUE(rebind(Before, FirstImpl, LaterImpl, Rebound));
  EXPECT_EQ(Rebound, After);
  ASSERT_TRUE(rebind(After, LaterImpl, FirstImpl, Rebound));
  EXPECT_EQ(Rebound, Before);
}

TEST(OhmTraitImports, RejectsELFNameCollisions) {
  for (const auto &Extra :
       {("$" + Name +
         " = comdat any\n"
         "define linkonce_odr i32 @other() comdat($" +
         Name + ") { ret i32 0 }\n")
            .str(),
        ("@\"" + Name + "@V1\" = global i32 0\n").str(),
        ("@\"" + Longer + "@@V2\" = global i32 0\n").str(),
        ("@other = global i32 0, section \"" + Longer + "\"\n").str()}) {
    auto Before = source(Name) + Extra;
    auto After = source(Longer) + Extra;
    Bytes Donor, Key, Manifest, NextKey, NextManifest, Rebound;
    ASSERT_TRUE(emit(Before, Donor));
    ASSERT_TRUE(snapshot(Before, Key, Manifest));
    ASSERT_TRUE(snapshot(After, NextKey, NextManifest));
    ASSERT_EQ(Key, NextKey);
    EXPECT_FALSE(ohm::rebindTraitImports(bytes(Donor), bytes(Manifest),
                                         bytes(NextManifest), Rebound));
  }
}

TEST(OhmTraitImports, RejectsMismatchedObjectOrMethod) {
  Bytes Before, Out, Data, Collision, Defined;
  ASSERT_TRUE(emit(source(Name), Before));
  EXPECT_FALSE(rebind(Before, Name, Other, Out));
  EXPECT_FALSE(rebind(Before, Longer, Name, Out));
  Before.pop_back();
  EXPECT_FALSE(rebind(Before, Name, Longer, Out));
  ASSERT_TRUE(
      emit(source(Name) + ("@ptr = constant ptr @" + Name + "\n").str(), Data));
  EXPECT_FALSE(rebind(Data, Name, Longer, Out));
  ASSERT_TRUE(emit(source(Name) + ("@" + Longer + " = global i32 0\n").str(),
                   Collision));
  EXPECT_FALSE(rebind(Collision, Name, Longer, Out));
  ASSERT_TRUE(
      emit(source(Other) + ("define i32 @" + Name + "(){ret i32 0}").str(),
           Defined));
  EXPECT_FALSE(rebind(Defined, Name, Longer, Out));
}
constexpr StringLiteral ShortImpl =
    "_RINvXs2_NtCs7_4demo5localNtB6_4ItemNtCs4_6traits5Trait4readNtCs1_3arg4DataEB8_";
constexpr StringLiteral LongImpl =
    "_RINvXs3az_NtCs7_4demo5localNtB8_4ItemNtCs4_6traits5Trait4readNtCs1_3arg4DataEBa_";
static std::string machineIR(StringRef Name, unsigned Value = 4) {
  return ("target triple = \"x86_64-unknown-linux-gnu\"\n"
          "declare i32 @" + Name +
          "(i32)\n"
          "define i32 @caller() {\n"
          "  %v = call i32 @" + Name + "(i32 " + Twine(Value) +
          ")\n  ret i32 %v\n}\n").str();
}

static bool machineSignature(StringRef IR, Bytes &Key, Bytes &Manifest) {
  LLVMContext C;
  auto M = read(C, IR);
  return M && ohm::writeMachineImportSignature(*M, Key, Manifest);
}

TEST(OhmTraitImports, RebindsOnlyTheGenericImplOrdinal) {
  Bytes Key, Names, Old, OtherKey, OtherNames, Current, Rebound;
  ASSERT_TRUE(machineSignature(machineIR(ShortImpl), Key, Names));
  ASSERT_TRUE(machineSignature(machineIR(LongImpl), OtherKey, OtherNames));
  EXPECT_EQ(Key, OtherKey);
  EXPECT_NE(Names, OtherNames);
  ASSERT_TRUE(emit(machineIR(ShortImpl), Old));
  ASSERT_TRUE(emit(machineIR(LongImpl), Current));
  ASSERT_NE(Old, Current);
  ASSERT_TRUE(ohm::rebindMachineImports(bytes(Old), bytes(Names),
                                        bytes(OtherNames), Rebound));
  EXPECT_EQ(Rebound, Current);
  Bytes Changed, SameNames;
  ASSERT_TRUE(machineSignature(machineIR(ShortImpl, 5), Changed, SameNames));
  EXPECT_EQ(Names, SameNames);
  EXPECT_NE(Key, Changed);
  Bytes WrongNames(OtherNames);
  WrongNames[WrongNames.size() - 4] = '3';
  EXPECT_FALSE(ohm::rebindMachineImports(bytes(Old), bytes(Names),
                                         bytes(WrongNames), Rebound));
  Bytes Extra(OtherNames);
  Extra.append(OtherNames.begin(), OtherNames.end());
  EXPECT_FALSE(ohm::rebindMachineImports(bytes(Old), bytes(Names),
                                         bytes(Extra), Rebound));
  OtherNames.pop_back();
  EXPECT_FALSE(ohm::rebindMachineImports(bytes(Old), bytes(Names),
                                         bytes(OtherNames), Rebound));
}

TEST(OhmTraitImports, RequiresClosedOptimizerInputForProviders) {
  constexpr StringLiteral Path =
      "_RINvNtCs1_4core3ptr9drop_glueINtNtCs2_5alloc3vec3VecNtCs3_4demo4ItemEE";
  auto First = (Path + "Cs4_3one").str();
  auto Next = (Path + "Cs5_6second").str();
  auto Sign = [](StringRef IR, Bytes &Key, Bytes &Names) {
    LLVMContext C;
    auto M = read(C, IR);
    return M && ohm::writeProviderOptimizerSignature(*M, Key, Names);
  };
  Bytes Key, Names, Other, OtherNames, Changed, SameNames;
  ASSERT_TRUE(Sign(machineIR(First), Key, Names));
  ASSERT_TRUE(Sign(machineIR(Next), Other, OtherNames));
  EXPECT_EQ(Key, Other);
  EXPECT_NE(Names, OtherNames);
  ASSERT_TRUE(Sign(machineIR(First, 5), Changed, SameNames));
  EXPECT_NE(Key, Changed);
  EXPECT_EQ(Names, SameNames);
  Bytes K, N;
  EXPECT_FALSE(Sign(machineIR(ShortImpl), K, N));
  EXPECT_FALSE(Sign(machineIR(First) + "@addr = global ptr @" + First + "\n",
                    K, N));
  auto IR = machineIR(First) + R"(
    declare void @llvm.experimental.noalias.scope.decl(metadata)
    define void @f() {
      call void @llvm.experimental.noalias.scope.decl(metadata !2)
      call void @llvm.experimental.noalias.scope.decl(metadata !2)
      ret void
    }
    !0 = distinct !{!0, !"domain"}
    !1 = distinct !{!1, !0, !"scope"}
    !2 = !{!1}
  )";
  Bytes Machine, Imports;
  ASSERT_TRUE(machineSignature(IR, Machine, Imports));
  EXPECT_FALSE(Sign(IR, K, N));
}

TEST(OhmTraitImports, RebindsOnlyTheInstantiatingCrate) {
  constexpr StringLiteral Path =
      "_RINvNtCs1_4core3ptr9drop_glueINtNtCs2_5alloc3vec3VecNtCs3_4demo4ItemEE";
  auto First = (Path + "Cs4_3one").str();
  auto Next = (Path + "Cs5_6second").str();
  Bytes Key, Names, Old, OtherKey, OtherNames, Current, Rebound;
  ASSERT_TRUE(machineSignature(machineIR(First), Key, Names));
  ASSERT_TRUE(machineSignature(machineIR(Next), OtherKey, OtherNames));
  EXPECT_EQ(Key, OtherKey);
  EXPECT_NE(Names, OtherNames);
  ASSERT_TRUE(emit(machineIR(First), Old));
  ASSERT_TRUE(emit(machineIR(Next), Current));
  ASSERT_NE(Old, Current);
  ASSERT_TRUE(ohm::rebindMachineImports(bytes(Old), bytes(Names),
                                        bytes(OtherNames), Rebound));
  EXPECT_EQ(Rebound, Current);

  auto Type = Next;
  Type.replace(Type.find("Item"), 4, "Node");
  Bytes Changed, ChangedNames;
  ASSERT_TRUE(machineSignature(machineIR(Type), Changed, ChangedNames));
  EXPECT_NE(Key, Changed);
  EXPECT_FALSE(ohm::rebindMachineImports(bytes(Old), bytes(Names),
                                         bytes(ChangedNames), Rebound));

  for (auto Suffix : {"", "Cs4_6one", "Cs4_3oneE", "Cs4_3oneCs5_6second"}) {
    Bytes K, N;
    EXPECT_FALSE(machineSignature(machineIR((Path + Suffix).str()), K, N));
  }
  Bytes K, N;
  auto Alias = machineIR(First) + "declare i32 @\"\\01" + First + "\"(i32)\n";
  EXPECT_FALSE(machineSignature(Alias, K, N));
}

TEST(OhmTraitImports, PreservesImportTypesAndCallAttributes) {
  Bytes Key, Names, Changed, SameNames;
  auto IR = machineIR(ShortImpl);
  ASSERT_TRUE(machineSignature(IR, Key, Names));
  IR.replace(IR.find("(i32)\n"), 5, "(i64)");
  IR.replace(IR.find("(i32 4)"), 7, "(i64 4)");
  ASSERT_TRUE(machineSignature(IR, Changed, SameNames));
  EXPECT_EQ(Names, SameNames);
  EXPECT_NE(Key, Changed);
  Changed.clear();
  SameNames.clear();
  IR = machineIR(ShortImpl);
  IR.insert(IR.find("(i32 4)") + 5, "noundef ");
  ASSERT_TRUE(machineSignature(IR, Changed, SameNames));
  EXPECT_EQ(Names, SameNames);
  EXPECT_NE(Key, Changed);
}

TEST(OhmTraitImports, RejectsUnknownGenericNamesAndIndirectUses) {
  Bytes Key, Names;
  auto Reject = [&](StringRef IR) {
    Key.clear();
    Names.clear();
    EXPECT_FALSE(machineSignature(IR, Key, Names)) << IR.str();
  };
  for (StringRef Offset : {StringRef("B6_"), StringRef("B8_")}) {
    auto Broken = ShortImpl.str();
    Broken[Broken.find(Offset.str()) + 1] = '3';
    Reject(machineIR(Broken));
  }
  Reject(machineIR(ShortImpl) +
         ("@ptr = constant ptr @" + ShortImpl + "\n").str());
  Reject(machineIR(ShortImpl) +
         ("declare i32 @\"\\01" + ShortImpl + "\"(i32)\n").str());
  Reject(machineIR(ShortImpl) + "module asm \"nop\"\n");
  Reject(machineIR(ShortImpl) +
         "define void @f() { call void asm sideeffect \"\", \"\"() ret void }\n");
  Reject(withLines(ShortImpl, 12, 'a'));
  auto BadOrdinal = LongImpl.str();
  BadOrdinal[BadOrdinal.find("3az_")] = '0';
  Reject(machineIR(BadOrdinal));
  Reject(machineIR(ShortImpl) +
         ("declare i32 @" + LongImpl + "(i32)\n"
          "define i32 @ambiguous() { %v = call i32 @" + LongImpl +
          "(i32 4) ret i32 %v }\n").str());
}


#endif
} // namespace
