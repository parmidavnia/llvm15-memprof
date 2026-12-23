; RUN: opt -passes=attributor -attributor-manifest-internal -S < %s | FileCheck %s --check-prefixes=CHECK,TUNIT
; RUN: opt -passes=attributor-cgscc -attributor-manifest-internal -S < %s | FileCheck %s --check-prefixes=CHECK,CGSCC

; Rewriting @g can replace the tail call before @f's argument is repaired.
; Clear the tail marker on the surviving call without accessing the old one.

declare void @use(i32)

define internal i32 @g(ptr %q) {
  %v = load i32, ptr %q
  call void @use(i32 %v)
  ret i32 %v
}

define internal void @f(ptr %p) {
; CHECK-LABEL: define internal void @f(i32
; TUNIT: %r = call i32 @g(i32
; CGSCC: %r = call i32 @g(ptr
  %v = load i32, ptr %p
  call void @use(i32 %v)
  %r = tail call i32 @g(ptr %p)
  call void @use(i32 %r)
  ret void
}

define void @caller(i32 %x) {
  %a = alloca i32
  store i32 %x, ptr %a
  call void @f(ptr %a)
  ret void
}
