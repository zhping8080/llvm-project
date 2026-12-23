; REQUIRES: aarch64-registered-target
; RUN: llc -mtriple=aarch64-linux-gnu -O0 -global-isel -global-isel-abort=1 -verify-machineinstrs %s -o - | FileCheck %s --implicit-check-not='{{^[[:space:]]*b(l|lr|r)?[[:space:]]}}'
; RUN: llc -mtriple=aarch64-linux-gnu -O0 -mattr=+strict-align -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=STRICT --implicit-check-not='{{^[[:space:]]*b(l|lr|r)?[[:space:]]}}'

declare void @llvm.memset.inline.p0.i64(ptr, i8, i64 immarg, i1 immarg)
declare void @llvm.memset.inline.p0.i32(ptr, i8, i32 immarg, i1 immarg)

define void @empty(ptr %dst) {
; CHECK-LABEL: empty:
; CHECK-NOT: str
; CHECK: ret
  call void @llvm.memset.inline.p0.i64(ptr %dst, i8 0, i64 0, i1 false)
  ret void
}

define void @one(ptr %dst, i8 %v) {
; CHECK-LABEL: one:
; CHECK: strb w1, [x0]
; CHECK-NEXT: ret
  call void @llvm.memset.inline.p0.i32(ptr %dst, i8 %v, i32 1, i1 false)
  ret void
}

define void @dynamic_tail(ptr %dst, i8 %v) {
; CHECK-LABEL: dynamic_tail:
; CHECK: and {{w[0-9]+}}, w1, #0xff
; CHECK: mov {{w[0-9]+}}, #16843009
; CHECK: mul [[V:w[0-9]+]],
; CHECK: str [[V]], [x0]
; CHECK-NEXT: strb w1, [x0, #4]
; CHECK-NEXT: ret
  call void @llvm.memset.inline.p0.i64(ptr %dst, i8 %v, i64 5, i1 false)
  ret void
}

define void @pattern(ptr %dst) {
; CHECK-LABEL: pattern:
; CHECK: str w{{[0-9]+}}, [x0]
; CHECK: strh w{{[0-9]+}}, [x0, #4]
; CHECK: strb w{{[0-9]+}}, [x0, #6]
; CHECK-NEXT: ret
  call void @llvm.memset.inline.p0.i64(ptr %dst, i8 -86, i64 7, i1 false)
  ret void
}

define void @clear32(ptr %dst) {
; CHECK-LABEL: clear32:
; CHECK: str xzr, [x0]
; CHECK-NEXT: str xzr, [x0, #8]
; CHECK-NEXT: str xzr, [x0, #16]
; CHECK-NEXT: str xzr, [x0, #24]
; CHECK-NEXT: ret
; STRICT-LABEL: clear32:
; STRICT: ret
  call void @llvm.memset.inline.p0.i64(ptr %dst, i8 0, i64 32, i1 false)
  ret void
}
