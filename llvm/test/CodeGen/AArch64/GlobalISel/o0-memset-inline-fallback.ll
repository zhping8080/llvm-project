; REQUIRES: aarch64-registered-target
; RUN: llc -mtriple=aarch64-linux-gnu -O0 -verify-machineinstrs -pass-remarks-missed=gisel-select %s -o %t 2>&1 | FileCheck %s
; RUN: FileCheck %s --check-prefix=ASM --implicit-check-not='{{^[[:space:]]*b(l|lr|r)?[[:space:]]}}' < %t
; CHECK: cannot select: G_INTRINSIC_W_SIDE_EFFECTS intrinsic(@llvm.memset.inline){{.*}}(in function: large)
; CHECK: cannot select: G_INTRINSIC_W_SIDE_EFFECTS intrinsic(@llvm.memset.inline){{.*}}(in function: vol)
; CHECK: cannot select: G_INTRINSIC_W_SIDE_EFFECTS intrinsic(@llvm.memset.inline){{.*}}(in function: as1)
; ASM-LABEL: large:
; ASM: ret
; ASM-LABEL: vol:
; ASM: ret
; ASM-LABEL: as1:
; ASM: ret

declare void @llvm.memset.inline.p0.i64(ptr, i8, i64 immarg, i1 immarg)
declare void @llvm.memset.inline.p1.i64(ptr addrspace(1), i8, i64 immarg, i1 immarg)
define void @large(ptr %p, i8 %v) {
 call void @llvm.memset.inline.p0.i64(ptr %p, i8 %v, i64 33, i1 false)
 ret void
}
define void @vol(ptr %p) {
 call void @llvm.memset.inline.p0.i64(ptr %p, i8 0, i64 8, i1 true)
 ret void
}
define void @as1(ptr addrspace(1) %p) {
 call void @llvm.memset.inline.p1.i64(ptr addrspace(1) %p, i8 0, i64 8, i1 false)
 ret void
}
