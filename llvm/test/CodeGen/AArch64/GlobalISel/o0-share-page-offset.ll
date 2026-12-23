; REQUIRES: aarch64-registered-target
; RUN: llc -O0 -mtriple=aarch64-unknown-linux-gnu -global-isel -global-isel-abort=1 -verify-machineinstrs -stop-after=aarch64-O0-prelegalizer-combiner %s -o - | FileCheck %s

define void @pages(ptr %a, ptr %b, i1 %c) {
entry:
  %p = getelementptr i8, ptr %a, i64 4097
  store volatile i8 1, ptr %p
  %q = getelementptr i8, ptr %a, i64 4098
  store volatile i8 2, ptr %q
  %r = getelementptr i8, ptr %b, i64 4097
  store volatile i8 3, ptr %r
  %s = getelementptr i8, ptr %a, i64 8193
  store volatile i8 4, ptr %s
  br i1 %c, label %next, label %exit
next:
  %t = getelementptr i8, ptr %a, i64 4099
  store volatile i8 5, ptr %t
  br label %exit
exit:
  ret void
}

; CHECK-LABEL: name: pages
; CHECK: bb.{{[0-9]+}}.entry:
; CHECK: [[A:%[0-9]+]]:_(p0) = COPY $x0
; CHECK: [[B:%[0-9]+]]:_(p0) = COPY $x1
; CHECK: [[OFF:%[0-9]+]]:_(s64) = G_CONSTANT i64 4096
; CHECK: [[PAGE:%[0-9]+]]:_(p0) = G_PTR_ADD [[A]], [[OFF]]
; CHECK: G_PTR_ADD [[PAGE]],
; CHECK-NOT: G_PTR_ADD [[A]],
; CHECK: G_PTR_ADD [[PAGE]],
; CHECK: G_PTR_ADD [[B]],
; CHECK: [[OFF2:%[0-9]+]]:_(s64) = G_CONSTANT i64 8192
; CHECK: G_PTR_ADD [[A]], [[OFF2]]
; CHECK: bb.{{[0-9]+}}.next:
; CHECK: [[NEXT:%[0-9]+]]:_(s64) = G_CONSTANT i64 4096
; CHECK: G_PTR_ADD [[A]], [[NEXT]]
