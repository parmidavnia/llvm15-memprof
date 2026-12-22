; RUN: opt -passes=attributor -verify-each -S < %s | FileCheck %s
; RUN: opt -enable-new-pm=0 -attributor -verify-each -S < %s | FileCheck %s
;
; Adapted from upstream fe5ad843d83a (#192012). A side-effect-free callbr
; is a terminator and must not be queued for generic dead-instruction deletion.
; LLVM 15 uses readnone rather than memory(none). Keep the normal and
; indirect destinations distinct for its verifier.
;
; CHECK-LABEL: define {{.*}}i32 @callbr_is_not_deleted_as_dead_callbase(
; CHECK: callbr void asm
; CHECK: ret i32 0

define i32 @callbr_is_not_deleted_as_dead_callbase() {
entry:
  callbr void asm "", "!i"() #0
          to label %common.ret [label %indirect.ret]

common.ret:
  ret i32 0

indirect.ret:
  ret i32 0
}

attributes #0 = { nounwind readnone }
