//=== lib/CodeGen/GlobalISel/AArch64O0PreLegalizerCombiner.cpp ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass does combining of machine instructions at the generic MI level,
// before the legalizer.
//
//===----------------------------------------------------------------------===//

#include "AArch64GlobalISelUtils.h"
#include "AArch64Subtarget.h"
#include "AArch64TargetMachine.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/CodeGen/GlobalISel/Combiner.h"
#include "llvm/CodeGen/GlobalISel/CombinerHelper.h"
#include "llvm/CodeGen/GlobalISel/CombinerInfo.h"
#include "llvm/CodeGen/GlobalISel/GISelKnownBits.h"
#include "llvm/CodeGen/GlobalISel/MIPatternMatch.h"
#include "llvm/CodeGen/GlobalISel/MachineIRBuilder.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetPassConfig.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/Debug.h"

#define DEBUG_TYPE "aarch64-O0-prelegalizer-combiner"

using namespace llvm;
using namespace MIPatternMatch;

class AArch64O0PreLegalizerCombinerHelperState {
protected:
  CombinerHelper &Helper;

public:
  AArch64O0PreLegalizerCombinerHelperState(CombinerHelper &Helper)
      : Helper(Helper) {}
};

/// PLC address-loading compaction (see SafePlcPipeline/docs/diagnosis-isel-combine.md §8.4):
///
/// The PLC VariableAddress pass materializes every global variable's absolute
/// address as `inttoptr(const)`. After IR translation that becomes a
/// `G_PTR_ADD (G_INTTOPTR base), offset` where the offset is a large constant
/// (up to ~1.16MB = 21 bits for the GVS block). The default O0 lowering of a
/// non-4KB-aligned offset wider than 12 bits materializes the *whole* offset
/// into a register (MOVi32imm/MOVi64imm) and emits a register-offset load, e.g.
///
///   mov  w8, #lo16          ; offset
///   movk w8, #hi16, lsl #16
///   mov  w9, w8             ; copy into index reg
///   mov  x8, #base          ; base low
///   movk x8, #base, lsl #32
///   ldr  s0, [x8, x9]
///
/// That is 5-6 instructions per access. Splitting the offset into a 4KB-aligned
/// high part and a 12-bit low part lets each half fold into a single ADD
/// immediate:
///
///   mov  x8, #base          ; base low
///   movk x8, #base, lsl #32
///   add  x8, x8, #hi, lsl #12
///   ldr  s0, [x8, #lo]
///
/// (4 instructions per access; with the per-function base bootstrap amortized,
/// the net win is ~33% of address-loading instructions — see §8.4.)
///
/// Match a G_PTR_ADD whose offset is a constant that is (a) wider than 12 bits
/// and (b) not 4KB-aligned, so it cannot be encoded in a single ADD immediate.
static bool matchSplitLargePtrAddOffset(MachineInstr &MI,
                                        MachineRegisterInfo &MRI,
                                        uint64_t &Off) {
  if (MI.getOpcode() != TargetOpcode::G_PTR_ADD)
    return false;
  // Note: use getIConstantVRegVal (NOT the WithLookThrough variant) so that a
  // G_PTR_ADD whose offset is itself a folded G_PTR_ADD+constant chain is not
  // re-matched. Otherwise the two-step result we build below would be folded
  // back into the original large offset and we would loop forever.
  auto Cst = getIConstantVRegVal(MI.getOperand(2).getReg(), MRI);
  if (!Cst)
    return false;
  Off = Cst->getZExtValue();
  // Only split when it actually helps: not encodable as a single ADD
  // immediate (12-bit, or 4KB-aligned 12-bit-shifted), and the high part is
  // non-zero.
  if (Off <= 0xfff)
    return false;                    // single ADDXri #imm
  if ((Off & 0xfff) == 0)
    return false;                    // single ADDXri #imm, lsl #12
  return true;
}

/// Apply: rewrite  dst = G_PTR_ADD base, Off  into
///         mid = G_PTR_ADD base, Hi   (Hi = Off & ~0xfff, 4KB-aligned)
///         dst = G_PTR_ADD mid,  Lo   (Lo = Off & 0xfff)
static bool applySplitLargePtrAddOffset(MachineInstr &MI,
                                        MachineRegisterInfo &MRI,
                                        MachineIRBuilder &B,
                                        GISelChangeObserver &Observer,
                                        uint64_t &Off) {
  uint64_t Hi = Off & ~0xfffULL;
  uint64_t Lo = Off & 0xfffULL;
  Register Base = MI.getOperand(1).getReg();
  Register Dst = MI.getOperand(0).getReg();
  LLT PtrTy = MRI.getType(Dst);
  // Erase the original G_PTR_ADD and rebuild it as a two-step add. We build
  // into the original destination register so its uses are unaffected. Set the
  // insertion point to the next node first, since MI is about to be erased.
  B.setInstrAndDebugLoc(*MI.getNextNode());
  Observer.erasingInstr(MI);
  MI.eraseFromParent();

  auto HiCst = B.buildConstant(LLT::scalar(64), Hi);
  auto Mid = B.buildPtrAdd(PtrTy, Base, HiCst);
  auto LoCst = B.buildConstant(LLT::scalar(64), Lo);
  B.buildPtrAdd(Dst, Mid.getReg(0), LoCst);
  return true;
}

#define AARCH64O0PRELEGALIZERCOMBINERHELPER_GENCOMBINERHELPER_DEPS
#include "AArch64GenO0PreLegalizeGICombiner.inc"
#undef AARCH64O0PRELEGALIZERCOMBINERHELPER_GENCOMBINERHELPER_DEPS

namespace {
#define AARCH64O0PRELEGALIZERCOMBINERHELPER_GENCOMBINERHELPER_H
#include "AArch64GenO0PreLegalizeGICombiner.inc"
#undef AARCH64O0PRELEGALIZERCOMBINERHELPER_GENCOMBINERHELPER_H

class AArch64O0PreLegalizerCombinerInfo : public CombinerInfo {
  GISelKnownBits *KB;
  MachineDominatorTree *MDT;
  AArch64GenO0PreLegalizerCombinerHelperRuleConfig GeneratedRuleCfg;

public:
  AArch64O0PreLegalizerCombinerInfo(bool EnableOpt, bool OptSize, bool MinSize,
                                    GISelKnownBits *KB,
                                    MachineDominatorTree *MDT)
      : CombinerInfo(/*AllowIllegalOps*/ true, /*ShouldLegalizeIllegal*/ false,
                     /*LegalizerInfo*/ nullptr, EnableOpt, OptSize, MinSize),
        KB(KB), MDT(MDT) {
    if (!GeneratedRuleCfg.parseCommandLineOption())
      report_fatal_error("Invalid rule identifier");
  }

  bool combine(GISelChangeObserver &Observer, MachineInstr &MI,
               MachineIRBuilder &B) const override;
};

// LLVM 15 translates memset.inline to a generic intrinsic without an MMO.
// Do not turn it into G_MEMSET: legalization may introduce a library call.
static bool tryInlineSmallMemset(MachineInstr &MI, MachineIRBuilder &B) {
  if (MI.getIntrinsicID() != Intrinsic::memset_inline ||
      MI.getNumExplicitOperands() != 5 || !MI.getOperand(1).isReg() ||
      !MI.getOperand(2).isReg() || !MI.getOperand(3).isImm() ||
      !MI.getOperand(4).isImm() || MI.getOperand(4).getImm() != 0 ||
      !MI.memoperands_empty())
    return false;

  uint64_t Len = MI.getOperand(3).getImm();
  Register Dst = MI.getOperand(1).getReg();
  Register Byte = MI.getOperand(2).getReg();
  auto &MRI = MI.getMF()->getRegInfo();
  if (Len > 32 || MRI.getType(Dst) != LLT::pointer(0, 64) ||
      MRI.getType(Byte) != LLT::scalar(8))
    return false;

  // Alignment information is unavailable. Use only byte stores on strict
  // alignment targets and never write outside [Dst, Dst + Len).
  bool Strict = MI.getMF()->getSubtarget<AArch64Subtarget>().requiresStrictAlign();
  B.setInstrAndDebugLoc(MI);
  Register Splat;
  for (unsigned Offset = 0; Offset < Len;) {
    unsigned Size = Strict ? 1 : PowerOf2Floor(std::min<uint64_t>(8, Len - Offset));
    Register Val = Byte;
    if (Size > 1) {
      LLT Ty = LLT::scalar(Size * 8);
      if (!Splat) {
        if (auto C = getIConstantVRegVal(Byte, MRI)) {
          Splat = B.buildConstant(Ty, APInt::getSplat(Size * 8, *C)).getReg(0);
        } else {
          auto Ones = B.buildConstant(Ty, APInt::getSplat(Size * 8, APInt(8, 1)));
          Splat = B.buildMul(Ty, B.buildZExt(Ty, Byte), Ones).getReg(0);
        }
      }
      Val = MRI.getType(Splat) == Ty ? Splat : B.buildTrunc(Ty, Splat).getReg(0);
    }
    Register Addr;
    B.materializePtrAdd(Addr, Dst, LLT::scalar(64), Offset);
    B.buildStore(Val, Addr, MachinePointerInfo(), Align(1));
    Offset += Size;
  }
  MI.eraseFromParent();
  return true;
}

bool AArch64O0PreLegalizerCombinerInfo::combine(GISelChangeObserver &Observer,
                                                MachineInstr &MI,
                                                MachineIRBuilder &B) const {
  CombinerHelper Helper(Observer, B, KB, MDT);
  AArch64GenO0PreLegalizerCombinerHelper Generated(GeneratedRuleCfg, Helper);

  if (Generated.tryCombineAll(Observer, MI, B))
    return true;

  unsigned Opc = MI.getOpcode();
  switch (Opc) {
  case TargetOpcode::G_PTR_ADD: {
    uint64_t Off;
    if (matchSplitLargePtrAddOffset(MI, B.getMF().getRegInfo(), Off))
      return applySplitLargePtrAddOffset(MI, B.getMF().getRegInfo(), B,
                                         Observer, Off);
    return false;
  }
  case TargetOpcode::G_CONCAT_VECTORS:
    return Helper.tryCombineConcatVectors(MI);
  case TargetOpcode::G_SHUFFLE_VECTOR:
    return Helper.tryCombineShuffleVector(MI);
  case TargetOpcode::G_INTRINSIC_W_SIDE_EFFECTS:
    return tryInlineSmallMemset(MI, B);
  case TargetOpcode::G_MEMCPY_INLINE:
    return Helper.tryEmitMemcpyInline(MI);
  case TargetOpcode::G_MEMCPY:
  case TargetOpcode::G_MEMMOVE:
  case TargetOpcode::G_MEMSET: {
    // At -O0 set a maxlen of 32 to inline;
    unsigned MaxLen = 32;
    // Try to inline memcpy type calls if optimizations are enabled.
    if (Helper.tryCombineMemCpyFamily(MI, MaxLen))
      return true;
    if (Opc == TargetOpcode::G_MEMSET)
      return llvm::AArch64GISelUtils::tryEmitBZero(MI, B, EnableMinSize);
    return false;
  }
  }

  return false;
}

#define AARCH64O0PRELEGALIZERCOMBINERHELPER_GENCOMBINERHELPER_CPP
#include "AArch64GenO0PreLegalizeGICombiner.inc"
#undef AARCH64O0PRELEGALIZERCOMBINERHELPER_GENCOMBINERHELPER_CPP

// Pass boilerplate
// ================

class AArch64O0PreLegalizerCombiner : public MachineFunctionPass {
public:
  static char ID;

  AArch64O0PreLegalizerCombiner();

  StringRef getPassName() const override {
    return "AArch64O0PreLegalizerCombiner";
  }

  bool runOnMachineFunction(MachineFunction &MF) override;

  void getAnalysisUsage(AnalysisUsage &AU) const override;
};
} // end anonymous namespace

void AArch64O0PreLegalizerCombiner::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.addRequired<TargetPassConfig>();
  AU.setPreservesCFG();
  getSelectionDAGFallbackAnalysisUsage(AU);
  AU.addRequired<GISelKnownBitsAnalysis>();
  AU.addPreserved<GISelKnownBitsAnalysis>();
  MachineFunctionPass::getAnalysisUsage(AU);
}

AArch64O0PreLegalizerCombiner::AArch64O0PreLegalizerCombiner()
    : MachineFunctionPass(ID) {
  initializeAArch64O0PreLegalizerCombinerPass(*PassRegistry::getPassRegistry());
}

bool AArch64O0PreLegalizerCombiner::runOnMachineFunction(MachineFunction &MF) {
  if (MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::FailedISel))
    return false;
  auto &TPC = getAnalysis<TargetPassConfig>();

  const Function &F = MF.getFunction();
  GISelKnownBits *KB = &getAnalysis<GISelKnownBitsAnalysis>().get(MF);
  AArch64O0PreLegalizerCombinerInfo PCInfo(
      false, F.hasOptSize(), F.hasMinSize(), KB, nullptr /* MDT */);
  Combiner C(PCInfo, &TPC);
  bool Changed = C.combineMachineInstrs(MF, nullptr /* CSEInfo */);
  // Reuse page additions after offset splitting and before the localizer.
  // Within one block the first definition dominates subsequent uses.
  auto &MRI = MF.getRegInfo();
  for (auto &MBB : MF) {
    DenseMap<std::pair<Register, uint64_t>, Register> Pages;
    for (auto &MI : make_early_inc_range(MBB)) {
      if (MI.getOpcode() != TargetOpcode::G_PTR_ADD || MI.getFlags())
        continue;
      Register Dst = MI.getOperand(0).getReg();
      Register Base = MI.getOperand(1).getReg();
      if (!Base.isVirtual() || MRI.getType(Base) != LLT::pointer(0, 64))
        continue;
      auto Off = getIConstantVRegVal(MI.getOperand(2).getReg(), MRI);
      if (!Off || Off->getBitWidth() != 64 || Off->isZero() ||
          Off->getZExtValue() > 0xfff000 || (Off->getZExtValue() & 4095))
        continue;
      auto Key = std::make_pair(Base, Off->getZExtValue());
      auto Found = Pages.try_emplace(Key, Dst);
      if (!Found.second && MRI.getRegClassOrNull(Dst) == nullptr &&
          MRI.getRegClassOrNull(Found.first->second) == nullptr) {
        MRI.replaceRegWith(Dst, Found.first->second);
        MI.eraseFromParent();
        Changed = true;
      }
    }
  }
  return Changed;
}

char AArch64O0PreLegalizerCombiner::ID = 0;
INITIALIZE_PASS_BEGIN(AArch64O0PreLegalizerCombiner, DEBUG_TYPE,
                      "Combine AArch64 machine instrs before legalization",
                      false, false)
INITIALIZE_PASS_DEPENDENCY(TargetPassConfig)
INITIALIZE_PASS_DEPENDENCY(GISelKnownBitsAnalysis)
INITIALIZE_PASS_DEPENDENCY(GISelCSEAnalysisWrapperPass)
INITIALIZE_PASS_END(AArch64O0PreLegalizerCombiner, DEBUG_TYPE,
                    "Combine AArch64 machine instrs before legalization", false,
                    false)

namespace llvm {
FunctionPass *createAArch64O0PreLegalizerCombiner() {
  return new AArch64O0PreLegalizerCombiner();
}
} // end namespace llvm
