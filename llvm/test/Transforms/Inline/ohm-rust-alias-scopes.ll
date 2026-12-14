; RUN: split-file %s %t
; RUN: opt -passes=always-inline -verify-each -S < %t/input.ll > %t/first
; RUN: FileCheck %s < %t/first
; RUN: sed 's/_RNvXs1M_/_RNvXs1N_/g' %t/input.ll | opt -passes=always-inline -verify-each -S > %t/second
; RUN: diff %t/first %t/second
; RUN: sed -e 's/dst/0/g' -e 's/src/1/g' %t/input.ll | opt -passes=always-inline -S | FileCheck %s

; A public callee, a different target or debug info keeps the labels.
; RUN: sed 's/internal void @_R/void @_R/' %t/input.ll | opt -passes=always-inline -S | FileCheck %s --check-prefix=NAMED
; RUN: sed 's/x86_64/aarch64/' %t/input.ll | opt -passes=always-inline -S | FileCheck %s --check-prefix=NAMED
; RUN: sed 's/unknown-linux-gnu/apple-darwin/' %t/input.ll | opt -passes=always-inline -S | FileCheck %s --check-prefix=NAMED
; RUN: cat %t/input.ll %t/debug.ll | opt -passes=always-inline -S | FileCheck %s --check-prefix=NAMED
; RUN: cat %t/input.ll %t/retained.ll | opt -passes=always-inline -S | FileCheck %s --check-prefix=RETAINED

; NAMED: !"_RNvXs1M_NtC3foo3barNtB6_1TNtC4core5Clone5clone: %dst"
; NAMED: !"_RNvXs1M_NtC3foo3barNtB6_1TNtC4core5Clone5clone"
; NAMED: !"_RNvXs1M_NtC3foo3barNtB6_1TNtC4core5Clone5clone: %src"

; RETAINED: !retain = !{!0}
; RETAINED: !0 = !{!"_RNvXs1M_NtC3foo3barNtB6_1TNtC4core5Clone5clone"}
; RETAINED-NOT: _RNvXs1M_

;--- input.ll
target triple = "x86_64-unknown-linux-gnu"

define internal void @_RNvXs1M_NtC3foo3barNtB6_1TNtC4core5Clone5clone(ptr noalias %dst, ptr noalias %src) unnamed_addr alwaysinline {
  %x = load i32, ptr %src
  store i32 %x, ptr %dst
  ret void
}

define internal void @other(ptr noalias %arg) alwaysinline {
  store i32 1, ptr %arg
  ret void
}

define void @caller(ptr %a, ptr %b) {
  call void @_RNvXs1M_NtC3foo3barNtB6_1TNtC4core5Clone5clone(ptr %a, ptr %b)
  call void @_RNvXs1M_NtC3foo3barNtB6_1TNtC4core5Clone5clone(ptr %b, ptr %a)
  call void @other(ptr %a)
  ret void
}

; Each inlining creates independent scopes, irrespective of the impl ordinal.
; CHECK-LABEL: define void @caller(
; CHECK: load i32, ptr %b, align 4, !alias.scope !3, !noalias !0
; CHECK: store i32 {{.*}}, ptr %a, align 4, !alias.scope !0, !noalias !3
; CHECK: load i32, ptr %a, align 4, !alias.scope !8, !noalias !5
; CHECK: store i32 {{.*}}, ptr %b, align 4, !alias.scope !5, !noalias !8
; CHECK: !0 = !{!1}
; CHECK-NEXT: !1 = distinct !{!1, !2}
; CHECK-NEXT: !2 = distinct !{!2}
; CHECK-NEXT: !3 = !{!4}
; CHECK-NEXT: !4 = distinct !{!4, !2}
; CHECK-NEXT: !5 = !{!6}
; CHECK-NEXT: !6 = distinct !{!6, !7}
; CHECK-NEXT: !7 = distinct !{!7}
; CHECK-NEXT: !8 = !{!9}
; CHECK-NEXT: !9 = distinct !{!9, !7}
; CHECK-NEXT: !10 = !{!11}
; CHECK-NEXT: !11 = distinct !{!11, !12, !"other: %arg"}
; CHECK-NEXT: !12 = distinct !{!12, !"other"}

;--- debug.ll
!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2}
!0 = distinct !DICompileUnit(language: DW_LANG_Rust, file: !1, producer: "front end", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly)
!1 = !DIFile(filename: "main.rs", directory: "/")
!2 = !{i32 2, !"Debug Info Version", i32 3}

;--- retained.ll
!retain = !{!0}
!0 = !{!"_RNvXs1M_NtC3foo3barNtB6_1TNtC4core5Clone5clone"}
