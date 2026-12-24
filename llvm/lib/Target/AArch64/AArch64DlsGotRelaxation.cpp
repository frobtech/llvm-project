//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Marks AArch64 ELF PIC GOT accesses (`adrp` + `ldr`) for Dynamically Linked
/// Storage (DLS) candidate globals and tags dependent 12-bit offset accesses
/// with `:dls_got_lo12:` and `:dls_lo12:` so the static linker can share GOT
/// anchor slots across translation units or fold non-DLS accesses to direct
/// PC-relative addressing.
///
//===----------------------------------------------------------------------===//
//
// Overview
// --------
// This late post-register-allocation pass runs at the start of
// `AArch64PassConfig::addPostBBSections` (for LP64 ELF PIC targets) after
// `LiveDebugValues`, `MachineOutliner`, and `BasicBlockSectionsPass`, once
// physical registers, debug values, and basic-block sections are finalized,
// while remaining ahead of `BranchRelaxation` and MC emission.
//
// Standard AArch64 ELF PIC code loads the address of a DLS-candidate global
// via an `ADRP` / `LDRXui` pair:
//
//   adrp x8, :got:g
//   ldr  x9, [x8, :got_lo12:g]
//   ldr  w0, [x9, #16]
//
// To let the static linker either share a single GOT anchor slot across
// nearby `SHF_DLS` globals (folding each global's intra-arena delta into its
// users) or fold non-DLS local definitions to zero-GOT PC-relative addressing,
// this pass attaches unique local pre-instruction marker symbols and rewrites
// the relocation specifiers into a two-level dependency tree:
//
//   .Ldls_got_page*:
//     adrp x8, :got:g
//   .Ldls_got_load*:
//     ldr  x9, [x8, :dls_got_lo12:.Ldls_got_page*]
//     ldr  w0, [x9, :dls_lo12:.Ldls_got_load* + 16]
//
// A single `ADRP` page base may feed multiple `LDRXui` GOT loads, and each
// `LDRXui` may feed multiple dependent unsigned-immediate load/store or
// unshifted `ADDXri` users. If the loaded pointer escapes (for example, it is
// passed to a call, copied, returned, merged across control flow, or used by
// an addressing mode that cannot absorb a 12-bit offset), the pass instead
// inserts an explicit self-add immediately after the GOT load:
//
//   add x9, x9, #:dls_lo12:.Ldls_got_load*
//
// so all downstream uses see the adjusted pointer while the linker can fold
// the add back to `nop` whenever the final offset is zero.
//
// Section and outlining isolation: running in `addPostBBSections` places this
// pass after `MachineOutliner` and `BasicBlockSectionsPass`. Forward
// propagation blocks edges crossing `MachineBasicBlock::getSectionID()` so
// markers and referencing relocations always remain in the same output section.
// `AArch64InstrInfo::getOutliningTypeImpl` also marks any instruction carrying
// a `.Ldls_got_*` pre-instruction symbol or a `MO_DLS_GOT_LO12` / `MO_DLS_LO12`
// operand as `Illegal` to outline.
//
// Analysis structure:
//   1. Candidate discovery: collect eligible `ADRP` `:got:` roots.
//   2. Backward bitmask GPR liveness: prevent dead registers from causing
//      spurious `LatticeOther` merges at CFG join points.
//   3. Phase 1 forward lattice: track each `ADRP` page register to all
//      matching `LDRXui` GOT loads (rejecting the `ADRP` on any non-GOT use).
//   4. Phase 2 forward lattice: track each active `LDRXui` pointer register to
//      foldable 12-bit users, marking `HasEscape` on any unsupported use or
//      CFG conflict.
//   5. Rewriting: attach `.Ldls_got_page*` / `.Ldls_got_load*` markers, rewrite
//      operands to `:dls_got_lo12:` / `:dls_lo12:`, or materialize self-`ADD`.
//
//===----------------------------------------------------------------------===//

#include "AArch64.h"
#include "AArch64InstrInfo.h"
#include "AArch64MachineFunctionInfo.h"
#include "AArch64Subtarget.h"
#include "MCTargetDesc/AArch64AddressingModes.h"
#include "Utils/AArch64BaseInfo.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallBitVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/iterator_range.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineFunctionAnalysisManager.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachinePassManager.h"
#include "llvm/CodeGen/TargetOpcodes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCSymbol.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Target/TargetMachine.h"
#include <array>
#include <cstdint>

using namespace llvm;

#define DEBUG_TYPE "aarch64-dls-got-relaxation"
#define PASS_NAME "AArch64 DLS GOT Relaxation"

static cl::opt<bool> EnableAArch64DlsRelaxMarkers(
    "aarch64-dls-relax-markers", cl::Hidden, cl::init(true),
    cl::desc("Emit ELF DLS GOT relaxation markers and :dls_lo12: relocations"));

namespace {

// Track the 31 allocatable 64-bit GPRs (X0-X28, FP/X29, LR/X30). Register 31
// (SP/XZR) cannot hold a relaxable GOT page base or loaded pointer result.
constexpr unsigned NumTrackedGPRs = 31;
constexpr std::array<MCPhysReg, NumTrackedGPRs> TrackedGPR64 = {
    AArch64::X0,  AArch64::X1,  AArch64::X2,  AArch64::X3,  AArch64::X4,
    AArch64::X5,  AArch64::X6,  AArch64::X7,  AArch64::X8,  AArch64::X9,
    AArch64::X10, AArch64::X11, AArch64::X12, AArch64::X13, AArch64::X14,
    AArch64::X15, AArch64::X16, AArch64::X17, AArch64::X18, AArch64::X19,
    AArch64::X20, AArch64::X21, AArch64::X22, AArch64::X23, AArch64::X24,
    AArch64::X25, AArch64::X26, AArch64::X27, AArch64::X28, AArch64::FP,
    AArch64::LR,
};

// Three-level forward dataflow lattice value per tracked GPR:
//   - LatticeBot (-1): unvisited / bottom element.
//   - Non-negative ID: uniquely known ADRP or LDRXui candidate index.
//   - LatticeOther (-2): unknown, clobbered, or conflicting CFG merge.
constexpr int32_t LatticeBot = -1;
constexpr int32_t LatticeOther = -2;
using LatticeState = std::array<int32_t, NumTrackedGPRs>;

// A dependent instruction (unsigned-immediate load/store or unshifted ADDXri)
// that can fold a `:dls_lo12:` offset directly into its immediate operand.
struct FoldableLo12Use {
  MachineInstr *MI = nullptr;
  // Log2 access scale (0..4 for 1/2/4/8/16-byte loads/stores; 0 for ADDXri).
  uint8_t ScaleShift = 0;
};

// A GOT pointer load (`LDRXui`) fed by a candidate `ADRP` page base.
struct GotLoadNode {
  MachineInstr *LoadMI = nullptr;
  // Index into `TrackedGPR64` for the loaded pointer destination register.
  unsigned RegIdx = 0;
  // True if the loaded pointer reaches any non-foldable use or CFG merge,
  // requiring an explicit self-`ADDXri` materialization after `LoadMI`.
  bool HasEscape = false;
  SmallVector<FoldableLo12Use, 4> Users;
};

// A candidate `ADRP` `:got:` root and all `LDRXui` GOT loads sharing its page.
struct AdrpCandidate {
  MachineInstr *AdrpMI = nullptr;
  const GlobalValue *GV = nullptr;
  // Index into `TrackedGPR64` for the `ADRP` destination page register.
  unsigned RegIdx = 0;
  // Cleared if any non-GOT-load use or conflicting CFG merge observes the page
  // register, or if no matching `LDRXui` loads exist.
  bool Eligible = true;
  SmallVector<uint32_t, 2> LoadIndices;
};

class AArch64DlsGotRelaxationLegacy : public MachineFunctionPass {
public:
  static char ID;

  AArch64DlsGotRelaxationLegacy() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override { return PASS_NAME; }

protected:
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
    MachineFunctionPass::getAnalysisUsage(AU);
  }

  bool runOnMachineFunction(MachineFunction &MF) override;
};

} // end anonymous namespace

char AArch64DlsGotRelaxationLegacy::ID = 0;

INITIALIZE_PASS(AArch64DlsGotRelaxationLegacy, DEBUG_TYPE, PASS_NAME, false,
                false)

FunctionPass *llvm::createAArch64DlsGotRelaxationPass() {
  return new AArch64DlsGotRelaxationLegacy();
}

// Returns the index in `TrackedGPR64` if `Reg` is an exact tracked 64-bit GPR,
// or -1 for SP, XZR, 32-bit subregisters, and non-GPR registers.
static int getTrackedRegIdx(Register Reg) {
  for (unsigned I = 0; I != NumTrackedGPRs; ++I)
    if (Reg == TrackedGPR64[I])
      return static_cast<int>(I);
  return -1;
}

// Returns true for meta-instructions that emit no machine code and must not
// affect register liveness or dataflow tracking.
static bool isNonCodeMetaInstr(const MachineInstr &MI) {
  return MI.isDebugInstr() || MI.isCFIInstruction() || MI.isPseudoProbe();
}

// Lattice meet operator for forward propagation: `LatticeBot` is the identity,
// identical candidate IDs stay intact, and distinct values merge to
// `LatticeOther`.
static int32_t meetValue(int32_t LHS, int32_t RHS) {
  if (LHS == LatticeBot)
    return RHS;
  if (RHS == LatticeBot || LHS == RHS)
    return LHS;
  return LatticeOther;
}

// Maps AArch64 unsigned-immediate scalar and FP/SIMD load/store opcodes to
// their log2 byte access scale (0 for 1B, 1 for 2B, 2 for 4B, 3 for 8B, and
// 4 for 16B Q-register accesses).
static bool getAArch64UnsignedLdstScaleShift(unsigned Opcode,
                                             uint8_t &ScaleShift) {
  switch (Opcode) {
  case AArch64::LDRBBui:
  case AArch64::LDRSBWui:
  case AArch64::LDRSBXui:
  case AArch64::STRBBui:
  case AArch64::LDRBui:
  case AArch64::STRBui:
    ScaleShift = 0;
    return true;
  case AArch64::LDRHHui:
  case AArch64::LDRSHWui:
  case AArch64::LDRSHXui:
  case AArch64::STRHHui:
  case AArch64::LDRHui:
  case AArch64::STRHui:
    ScaleShift = 1;
    return true;
  case AArch64::LDRWui:
  case AArch64::LDRSWui:
  case AArch64::STRWui:
  case AArch64::LDRSui:
  case AArch64::STRSui:
    ScaleShift = 2;
    return true;
  case AArch64::LDRXui:
  case AArch64::STRXui:
  case AArch64::LDRDui:
  case AArch64::STRDui:
    ScaleShift = 3;
    return true;
  case AArch64::LDRQui:
  case AArch64::STRQui:
    ScaleShift = 4;
    return true;
  default:
    return false;
  }
}

// Checks whether `MI` can absorb a `:dls_lo12:` relocation on `BaseGPR`.
// Accepts unshifted 64-bit `ADDXri` (`0 <= imm <= 4095`, `ScaleShift = 0`) and
// unsigned-immediate scalar/SIMD loads and stores (`0 <= scaledImm <= 4095`).
// Rejects inline asm and bundled instructions.
static bool isFoldableLo12Use(MachineInstr &MI, MCPhysReg BaseGPR,
                              uint8_t &ScaleShift) {
  if (MI.isInlineAsm() || MI.isBundled())
    return false;

  if (MI.getOpcode() == AArch64::ADDXri) {
    if (MI.getNumOperands() < 4)
      return false;
    const MachineOperand &RnMO = MI.getOperand(1);
    const MachineOperand &ImmMO = MI.getOperand(2);
    const MachineOperand &ShiftMO = MI.getOperand(3);
    if (!RnMO.isReg() || RnMO.getReg() != BaseGPR || !ImmMO.isImm() ||
        !ShiftMO.isImm() || AArch64_AM::getShiftValue(ShiftMO.getImm()) != 0)
      return false;
    int64_t Imm = ImmMO.getImm();
    if (Imm < 0 || Imm > 4095)
      return false;
    ScaleShift = 0;
    return true;
  }

  if (!getAArch64UnsignedLdstScaleShift(MI.getOpcode(), ScaleShift))
    return false;
  if (MI.getNumOperands() < 3)
    return false;
  const MachineOperand &RnMO = MI.getOperand(1);
  const MachineOperand &ImmMO = MI.getOperand(2);
  if (!RnMO.isReg() || RnMO.getReg() != BaseGPR || !ImmMO.isImm())
    return false;
  int64_t ScaledImm = ImmMO.getImm();
  return ScaledImm >= 0 && ScaledImm <= 4095;
}

// Computes backward bitmask liveness (`LiveIn[BBNum]`) for the 31 tracked
// 64-bit GPRs across `MF`. When `IncludeDebugValues` is false, forward lattice
// propagation uses `LiveIn` to avoid propagating dead registers across CFG
// joins, which would otherwise cause spurious `LatticeOther` conflicts. When
// `IncludeDebugValues` is true, `DBG_VALUE` uses are also included so debug
// value invalidation can reach dead-code successors.
static void computeBackwardGPRLiveness(const MachineFunction &MF,
                                       const TargetRegisterInfo &TRI,
                                       SmallVectorImpl<uint32_t> &LiveIn,
                                       bool IncludeDebugValues = false) {
  const unsigned NumBBs = MF.getNumBlockIDs();
  SmallVector<uint32_t, 16> Gen(NumBBs, 0);
  SmallVector<uint32_t, 16> Kill(NumBBs, 0);
  SmallVector<uint32_t, 16> KillBeforeFirstCall(NumBBs, 0);
  SmallVector<uint32_t, 16> KillBeforeFirstAsmBr(NumBBs, 0);
  SmallBitVector HasCall(NumBBs);
  SmallBitVector HasAsmBr(NumBBs);
  LiveIn.assign(NumBBs, 0);
  SmallVector<uint32_t, 16> LiveOut(NumBBs, 0);

  // Per-block backward summary: compute upward-exposed uses (`Gen`) and full
  // kills (`Kill`). Only exact 64-bit defs or regmasks kill a tracked GPR,
  // whereas any overlapping use (including 32-bit W-register reads) marks the
  // enclosing 64-bit GPR live.
  for (const MachineBasicBlock &MBB : MF) {
    unsigned BBNum = MBB.getNumber();
    uint32_t CurLive = 0;
    uint32_t CurKill = 0;
    for (const MachineInstr &MI : llvm::reverse(MBB)) {
      if (IncludeDebugValues && MI.isDebugValue()) {
        uint32_t DbgGen = 0;
        for (const MachineOperand &MO : MI.operands()) {
          if (MO.isReg() && MO.getReg().isValid() && MO.isUse() &&
              !MO.isUndef()) {
            Register Reg = MO.getReg();
            for (unsigned P = 0; P != NumTrackedGPRs; ++P)
              if (TRI.regsOverlap(Reg, TrackedGPR64[P]))
                DbgGen |= (uint32_t(1) << P);
          }
        }
        CurLive |= DbgGen;
        continue;
      }
      if (isNonCodeMetaInstr(MI))
        continue;

      uint32_t InstrKill = 0;
      uint32_t InstrGen = 0;
      for (const MachineOperand &MO : MI.operands()) {
        if (MO.isRegMask()) {
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (MO.clobbersPhysReg(TrackedGPR64[P]))
              InstrKill |= (uint32_t(1) << P);
          continue;
        }
        if (!MO.isReg() || !MO.getReg().isValid())
          continue;
        Register Reg = MO.getReg();
        if (MO.isDef()) {
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (Reg == TrackedGPR64[P])
              InstrKill |= (uint32_t(1) << P);
        }
        if (MO.isUse() && !MO.isUndef()) {
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (TRI.regsOverlap(Reg, TrackedGPR64[P]))
              InstrGen |= (uint32_t(1) << P);
        }
      }
      CurLive = (CurLive & ~InstrKill) | InstrGen;
      CurKill |= InstrKill;
    }
    Gen[BBNum] = CurLive;
    Kill[BBNum] = CurKill;

    // For blocks with abnormal successors (EH pads or `INLINEASM_BR` indirect
    // targets), a register killed after a throwing call or `INLINEASM_BR` can
    // still be live on the abnormal edge. Record kills strictly preceding the
    // first such instruction so abnormal-successor liveness propagates into
    // `LiveIn[BBNum]`.
    bool HasAbnormalSucc =
        llvm::any_of(MBB.successors(), [](const MachineBasicBlock *Succ) {
          return Succ->isEHPad() || Succ->isInlineAsmBrIndirectTarget();
        });
    if (HasAbnormalSucc) {
      uint32_t ForwardKill = 0;
      for (const MachineInstr &MI : MBB) {
        if (isNonCodeMetaInstr(MI))
          continue;
        if (!HasCall.test(BBNum) && MI.isCall()) {
          HasCall.set(BBNum);
          KillBeforeFirstCall[BBNum] = ForwardKill;
        }
        if (!HasAsmBr.test(BBNum) &&
            MI.getOpcode() == TargetOpcode::INLINEASM_BR) {
          HasAsmBr.set(BBNum);
          KillBeforeFirstAsmBr[BBNum] = ForwardKill;
        }
        for (const MachineOperand &MO : MI.operands()) {
          if (MO.isRegMask()) {
            for (unsigned P = 0; P != NumTrackedGPRs; ++P)
              if (MO.clobbersPhysReg(TrackedGPR64[P]))
                ForwardKill |= (uint32_t(1) << P);
            continue;
          }
          if (MO.isReg() && MO.getReg().isValid() && MO.isDef()) {
            Register Reg = MO.getReg();
            for (unsigned P = 0; P != NumTrackedGPRs; ++P)
              if (Reg == TrackedGPR64[P])
                ForwardKill |= (uint32_t(1) << P);
          }
        }
      }
    }
  }

  // Standard backward fixed-point iteration until `LiveIn`/`LiveOut` converge.
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (const MachineBasicBlock &MBB : llvm::reverse(MF)) {
      unsigned BBNum = MBB.getNumber();
      uint32_t Out = 0;
      uint32_t EHOut = 0;
      uint32_t AsmBrOut = 0;
      for (const MachineBasicBlock *Succ : MBB.successors()) {
        uint32_t SuccIn = LiveIn[Succ->getNumber()];
        Out |= SuccIn;
        if (Succ->isEHPad())
          EHOut |= SuccIn;
        if (Succ->isInlineAsmBrIndirectTarget())
          AsmBrOut |= SuccIn;
      }
      uint32_t In = Gen[BBNum] | (Out & ~Kill[BBNum]);
      if (HasCall.test(BBNum))
        In |= (EHOut & ~KillBeforeFirstCall[BBNum]);
      if (HasAsmBr.test(BBNum))
        In |= ((EHOut | AsmBrOut) & ~KillBeforeFirstAsmBr[BBNum]);
      if (Out != LiveOut[BBNum] || In != LiveIn[BBNum]) {
        LiveOut[BBNum] = Out;
        LiveIn[BBNum] = In;
        Changed = true;
      }
    }
  }
}

// Invalidates every `DBG_VALUE` instruction reachable from `DefMI` along a
// control-flow path that does not redefine or clobber `DefReg`. Using
// `DebugLiveIn` ensures cross-block `DBG_VALUE` instructions in dead-code
// successors, across basic-block sections, and past CFG joins are invalidated
// without introducing spurious `LatticeOther` conflicts on real code.
static void invalidateReachableDebugValues(const MachineFunction &MF,
                                           MachineInstr &DefMI,
                                           MCPhysReg DefReg, unsigned RegIdx,
                                           const TargetRegisterInfo &TRI,
                                           ArrayRef<uint32_t> DebugLiveIn) {
  SmallBitVector Visited(MF.getNumBlockIDs());
  SmallVector<MachineBasicBlock *, 8> Worklist;

  auto EnqueueSucc = [&](MachineBasicBlock *Succ) {
    unsigned SuccNum = Succ->getNumber();
    if (!Visited.test(SuccNum) && ((DebugLiveIn[SuccNum] >> RegIdx) & 1u)) {
      Visited.set(SuccNum);
      Worklist.push_back(Succ);
    }
  };

  auto ScanRange = [&](MachineBasicBlock &MBB,
                       MachineBasicBlock::iterator Begin) {
    bool Killed = false;
    for (MachineInstr &MI : llvm::make_range(Begin, MBB.end())) {
      if (MI.isDebugValue()) {
        for (const MachineOperand &MO : MI.operands()) {
          if (MO.isReg() && MO.getReg().isValid() && MO.isUse() &&
              !MO.isUndef() && TRI.regsOverlap(MO.getReg(), DefReg)) {
            MI.setDebugValueUndef();
            break;
          }
        }
        continue;
      }
      if (isNonCodeMetaInstr(MI))
        continue;

      if (MI.isCall() || MI.getOpcode() == TargetOpcode::INLINEASM_BR) {
        for (MachineBasicBlock *Succ : MBB.successors()) {
          if (Succ->isEHPad() ||
              (MI.getOpcode() == TargetOpcode::INLINEASM_BR &&
               Succ->isInlineAsmBrIndirectTarget()))
            EnqueueSucc(Succ);
        }
      }

      for (const MachineOperand &MO : MI.operands()) {
        if (MO.isRegMask()) {
          if (MO.clobbersPhysReg(DefReg)) {
            Killed = true;
            break;
          }
          continue;
        }
        if (MO.isReg() && MO.getReg().isValid() && MO.isDef() &&
            TRI.regsOverlap(MO.getReg(), DefReg)) {
          Killed = true;
          break;
        }
      }
      if (Killed)
        break;
    }
    if (!Killed)
      for (MachineBasicBlock *Succ : MBB.successors())
        EnqueueSucc(Succ);
  };

  MachineBasicBlock &StartMBB = *DefMI.getParent();
  ScanRange(StartMBB, std::next(DefMI.getIterator()));
  while (!Worklist.empty()) {
    MachineBasicBlock *MBB = Worklist.pop_back_val();
    ScanRange(*MBB, MBB->begin());
  }
}

// Generic forward dataflow solver propagating candidate definition IDs
// (`LookupDef`) across `MF` for each of the 31 tracked GPRs.
//
// Function entries, EH pads, and address-taken blocks are pinned to
// `OtherState` on entry because registers may arrive with unknown values. At
// all other blocks, only registers marked live-in by `LiveIn` are joined from
// predecessors, keeping dead registers at `LatticeBot`.
template <typename DefLookupFn>
static void
computeForwardLattice(const MachineFunction &MF, const TargetRegisterInfo &TRI,
                      ArrayRef<uint32_t> LiveIn, DefLookupFn LookupDef,
                      SmallVectorImpl<LatticeState> &InStates,
                      SmallVectorImpl<LatticeState> &OutStates) {
  const unsigned NumBBs = MF.getNumBlockIDs();
  LatticeState BotState;
  BotState.fill(LatticeBot);
  LatticeState OtherState;
  OtherState.fill(LatticeOther);

  InStates.assign(NumBBs, BotState);
  OutStates.assign(NumBBs, BotState);

  auto IsPinnedOtherEntry = [&](const MachineBasicBlock &MBB) {
    return &MBB == &MF.front() || MBB.isEHPad() || MBB.hasAddressTaken();
  };

  // Transfer function for one instruction: first clobber every tracked GPR
  // overlapped by a regmask or def operand (including 32-bit W-register defs),
  // then install the new candidate ID if `MI` is a tracked definition. This
  // ordering handles self-overwriting definitions such as
  // `ldr x0, [x0, :got_lo12:g]` without losing the newly defined candidate.
  auto StepInstruction = [&](const MachineInstr &MI, LatticeState &State) {
    if (isNonCodeMetaInstr(MI))
      return;
    for (const MachineOperand &MO : MI.operands()) {
      if (MO.isRegMask()) {
        for (unsigned P = 0; P != NumTrackedGPRs; ++P)
          if (MO.clobbersPhysReg(TrackedGPR64[P]))
            State[P] = LatticeOther;
        continue;
      }
      if (MO.isReg() && MO.getReg().isValid() && MO.isDef()) {
        Register Reg = MO.getReg();
        for (unsigned P = 0; P != NumTrackedGPRs; ++P)
          if (TRI.regsOverlap(Reg, TrackedGPR64[P]))
            State[P] = LatticeOther;
      }
    }
    int32_t DefCandId = -1;
    unsigned DefRegIdx = 0;
    if (LookupDef(MI, DefCandId, DefRegIdx))
      State[DefRegIdx] = DefCandId;
  };

  for (const MachineBasicBlock &MBB : MF)
    if (IsPinnedOtherEntry(MBB))
      InStates[MBB.getNumber()] = OtherState;

  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (const MachineBasicBlock &MBB : MF) {
      unsigned BBNum = MBB.getNumber();
      LatticeState NewIn = BotState;
      if (IsPinnedOtherEntry(MBB)) {
        NewIn = OtherState;
      } else {
        uint32_t LiveMask = LiveIn[BBNum];
        for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
          if (!((LiveMask >> P) & 1u))
            continue;
          int32_t Val = LatticeBot;
          for (const MachineBasicBlock *Pred : MBB.predecessors()) {
            // Do not propagate markers across basic-block section boundaries;
            // treat cross-section edges as unknown so live candidates fall back
            // to ineligible/escaped within their own section.
            int32_t EdgeVal = Pred->getSectionID() == MBB.getSectionID()
                                  ? OutStates[Pred->getNumber()][P]
                                  : LatticeOther;
            Val = meetValue(Val, EdgeVal);
          }
          NewIn[P] = Val;
        }
      }

      LatticeState Cur = NewIn;
      for (const MachineInstr &MI : MBB)
        StepInstruction(MI, Cur);

      if (NewIn != InStates[BBNum] || Cur != OutStates[BBNum]) {
        InStates[BBNum] = NewIn;
        OutStates[BBNum] = Cur;
        Changed = true;
      }
    }
  }
}

static bool runAArch64DlsGotRelaxation(MachineFunction &MF) {
  if (!EnableAArch64DlsRelaxMarkers)
    return false;

  // DLS GOT relaxation relocations are defined only for LP64 ELF PIC code.
  const TargetMachine &TM = MF.getTarget();
  if (!TM.getTargetTriple().isOSBinFormatELF() ||
      TM.getRelocationModel() != Reloc::PIC_ || TM.getProgramPointerSize() != 8)
    return false;

  // Pointer-authenticated (signed) GOT entries use AUTH relocations and cannot
  // be shared through DLS anchors or folded to plain PC-relative addressing.
  if (MF.getInfo<AArch64FunctionInfo>()->hasELFSignedGOT())
    return false;

  const Module *M = MF.getFunction().getParent();
  if (!M || !M->getDls())
    return false;

  const AArch64Subtarget &ST = MF.getSubtarget<AArch64Subtarget>();
  const AArch64InstrInfo *TII = ST.getInstrInfo();
  const TargetRegisterInfo *TRI = ST.getRegisterInfo();

  // Discover candidate `ADRP Xpage, :got:GV` roots targeting zero-offset
  // DLS-eligible globals. Skip bundled instructions, instructions that already
  // carry a pre-instruction symbol, and MTE-tagged globals (which require
  // dedicated memtag GOT/relocation handling).
  SmallVector<AdrpCandidate, 8> AdrpCands;
  DenseMap<const MachineInstr *, uint32_t> AdrpByMI;

  for (MachineBasicBlock &MBB : MF) {
    for (MachineInstr &MI : MBB) {
      if (MI.getOpcode() != AArch64::ADRP || MI.isBundled() ||
          MI.getPreInstrSymbol() != nullptr)
        continue;
      const MachineOperand &DstMO = MI.getOperand(0);
      const MachineOperand &SymMO = MI.getOperand(1);
      if (!DstMO.isReg() || !SymMO.isGlobal() || SymMO.getOffset() != 0 ||
          SymMO.getTargetFlags() != (AArch64II::MO_GOT | AArch64II::MO_PAGE))
        continue;
      int RegIdx = getTrackedRegIdx(DstMO.getReg());
      const GlobalValue *GV = SymMO.getGlobal();
      if (RegIdx < 0 || !TM.mayUseDls(GV))
        continue;
      if (const auto *GVar =
              dyn_cast_or_null<GlobalVariable>(GV->getAliaseeObject());
          GVar && GVar->isTagged())
        continue;

      uint32_t Idx = AdrpCands.size();
      AdrpCands.push_back({&MI, GV, static_cast<unsigned>(RegIdx), true, {}});
      AdrpByMI[&MI] = Idx;
    }
  }

  if (AdrpCands.empty())
    return false;

  SmallVector<uint32_t, 16> LiveIn;
  computeBackwardGPRLiveness(MF, *TRI, LiveIn);

  // Phase 1: Track ADRP page registers to their LDRXui GOT loads.
  SmallVector<LatticeState, 16> AdrpIn, AdrpOut;
  computeForwardLattice(
      MF, *TRI, LiveIn,
      [&](const MachineInstr &MI, int32_t &CandId, unsigned &RegIdx) {
        auto It = AdrpByMI.find(&MI);
        if (It == AdrpByMI.end())
          return false;
        CandId = static_cast<int32_t>(It->second);
        RegIdx = AdrpCands[It->second].RegIdx;
        return true;
      },
      AdrpIn, AdrpOut);

  // If a live-in page register merges to `LatticeOther` at a CFG join, any
  // predecessor `ADRP` feeding that register shares it with another reaching
  // value downstream and cannot safely be rewritten or nop'd by the linker.
  for (const MachineBasicBlock &MBB : MF) {
    unsigned BBNum = MBB.getNumber();
    uint32_t LiveMask = LiveIn[BBNum];
    for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
      if (!((LiveMask >> P) & 1u) || AdrpIn[BBNum][P] != LatticeOther)
        continue;
      for (const MachineBasicBlock *Pred : MBB.predecessors()) {
        int32_t PredVal = AdrpOut[Pred->getNumber()][P];
        if (PredVal >= 0)
          AdrpCands[PredVal].Eligible = false;
      }
    }
  }

  // Walk each block with the converged Phase 1 state to verify that every real
  // use of a candidate `ADRP` page register is a matching `LDRXui` GOT load of
  // the same global. Multiple `LDRXui` loads may share a single `ADRP`; any
  // other use (or a multi-operand/subregister use) disqualifies the `ADRP`.
  SmallVector<GotLoadNode, 8> Loads;
  DenseMap<const MachineInstr *, uint32_t> LoadByMI;

  for (MachineBasicBlock &MBB : MF) {
    uint32_t EHSuccLiveIn = 0;
    uint32_t AsmBrSuccLiveIn = 0;
    for (const MachineBasicBlock *Succ : MBB.successors()) {
      if (Succ->isEHPad())
        EHSuccLiveIn |= LiveIn[Succ->getNumber()];
      if (Succ->isInlineAsmBrIndirectTarget())
        AsmBrSuccLiveIn |= LiveIn[Succ->getNumber()];
    }

    LatticeState State = AdrpIn[MBB.getNumber()];
    for (MachineInstr &MI : MBB) {
      if (isNonCodeMetaInstr(MI))
        continue;

      // A throwing call or `INLINEASM_BR` can transfer control mid-block to an
      // EH pad or indirect target; disqualify any live page register visible
      // there before applying `MI`'s own uses and defs.
      uint32_t AbnormalLiveIn = 0;
      if (MI.isCall())
        AbnormalLiveIn |= EHSuccLiveIn;
      if (MI.getOpcode() == TargetOpcode::INLINEASM_BR)
        AbnormalLiveIn |= EHSuccLiveIn | AsmBrSuccLiveIn;
      if (AbnormalLiveIn) {
        for (unsigned P = 0; P != NumTrackedGPRs; ++P)
          if (((AbnormalLiveIn >> P) & 1u) && State[P] >= 0)
            AdrpCands[State[P]].Eligible = false;
      }

      // Inspect uses before applying defs so a self-overwriting GOT load such
      // as `ldr x0, [x0, :got_lo12:g]` matches the incoming `ADRP` on `x0`
      // before `x0` is clobbered below.
      for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
        int32_t AdrpId = State[P];
        if (AdrpId < 0)
          continue;

        unsigned UseCount = 0;
        for (const MachineOperand &MO : MI.operands()) {
          if (MO.isReg() && MO.getReg().isValid() && MO.isUse() &&
              !MO.isUndef() && TRI->regsOverlap(MO.getReg(), TrackedGPR64[P]))
            ++UseCount;
        }
        if (UseCount == 0)
          continue;

        AdrpCandidate &AC = AdrpCands[AdrpId];
        bool ValidGotLoad = false;
        if (UseCount == 1 && !MI.isBundled() &&
            MI.getPreInstrSymbol() == nullptr &&
            MI.getOpcode() == AArch64::LDRXui && MI.getNumOperands() >= 3) {
          const MachineOperand &DstMO = MI.getOperand(0);
          const MachineOperand &BaseMO = MI.getOperand(1);
          const MachineOperand &LoMO = MI.getOperand(2);
          int DstIdx = DstMO.isReg() ? getTrackedRegIdx(DstMO.getReg()) : -1;
          if (DstIdx >= 0 && BaseMO.isReg() &&
              BaseMO.getReg() == TrackedGPR64[P] && LoMO.isGlobal() &&
              LoMO.getGlobal() == AC.GV && LoMO.getOffset() == 0 &&
              LoMO.getTargetFlags() ==
                  (AArch64II::MO_GOT | AArch64II::MO_PAGEOFF |
                   AArch64II::MO_NC) &&
              !LoadByMI.contains(&MI)) {
            uint32_t LoadIdx = Loads.size();
            Loads.push_back({&MI, static_cast<unsigned>(DstIdx), false, {}});
            LoadByMI[&MI] = LoadIdx;
            AC.LoadIndices.push_back(LoadIdx);
            ValidGotLoad = true;
          }
        }
        if (!ValidGotLoad)
          AC.Eligible = false;
      }

      // Advance `State` past `MI`'s clobbers and defs, then re-seed if `MI` is
      // itself a candidate `ADRP`.
      for (const MachineOperand &MO : MI.operands()) {
        if (MO.isRegMask()) {
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (MO.clobbersPhysReg(TrackedGPR64[P]))
              State[P] = LatticeOther;
          continue;
        }
        if (MO.isReg() && MO.getReg().isValid() && MO.isDef()) {
          Register Reg = MO.getReg();
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (TRI->regsOverlap(Reg, TrackedGPR64[P]))
              State[P] = LatticeOther;
        }
      }
      auto It = AdrpByMI.find(&MI);
      if (It != AdrpByMI.end())
        State[AdrpCands[It->second].RegIdx] = static_cast<int32_t>(It->second);
    }
  }

  // Collect all `LDRXui` nodes belonging to surviving eligible `ADRP` roots.
  DenseMap<uint32_t, uint32_t> ActiveLoadToAdrp;
  for (uint32_t I = 0, E = AdrpCands.size(); I != E; ++I) {
    AdrpCandidate &AC = AdrpCands[I];
    if (!AC.Eligible || AC.LoadIndices.empty()) {
      AC.Eligible = false;
      continue;
    }
    for (uint32_t LoadIdx : AC.LoadIndices)
      ActiveLoadToAdrp[LoadIdx] = I;
  }

  if (ActiveLoadToAdrp.empty())
    return false;

  // Phase 2: Track GOT load result registers to dependent 12-bit offset users.
  SmallVector<LatticeState, 16> LoadIn, LoadOut;
  computeForwardLattice(
      MF, *TRI, LiveIn,
      [&](const MachineInstr &MI, int32_t &CandId, unsigned &RegIdx) {
        auto It = LoadByMI.find(&MI);
        if (It == LoadByMI.end() || !ActiveLoadToAdrp.contains(It->second))
          return false;
        CandId = static_cast<int32_t>(It->second);
        RegIdx = Loads[It->second].RegIdx;
        return true;
      },
      LoadIn, LoadOut);

  // If a live-in pointer register merges to `LatticeOther` at a CFG join, mark
  // each incoming load as `HasEscape` rather than disqualifying the tree: the
  // materialized self-`ADDXri` will produce the true pointer before the join.
  for (const MachineBasicBlock &MBB : MF) {
    unsigned BBNum = MBB.getNumber();
    uint32_t LiveMask = LiveIn[BBNum];
    for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
      if (!((LiveMask >> P) & 1u) || LoadIn[BBNum][P] != LatticeOther)
        continue;
      for (const MachineBasicBlock *Pred : MBB.predecessors()) {
        int32_t PredVal = LoadOut[Pred->getNumber()][P];
        if (PredVal >= 0)
          Loads[PredVal].HasEscape = true;
      }
    }
  }

  // Classify every use of each active GOT load's destination register as
  // either a foldable 12-bit offset user or an escape.
  for (MachineBasicBlock &MBB : MF) {
    uint32_t EHSuccLiveIn = 0;
    uint32_t AsmBrSuccLiveIn = 0;
    for (const MachineBasicBlock *Succ : MBB.successors()) {
      if (Succ->isEHPad())
        EHSuccLiveIn |= LiveIn[Succ->getNumber()];
      if (Succ->isInlineAsmBrIndirectTarget())
        AsmBrSuccLiveIn |= LiveIn[Succ->getNumber()];
    }

    LatticeState State = LoadIn[MBB.getNumber()];
    for (MachineInstr &MI : MBB) {
      if (isNonCodeMetaInstr(MI))
        continue;

      // Any pointer register live into an EH pad or `INLINEASM_BR` indirect
      // target escapes at the abnormal transfer point and must be materialized.
      uint32_t AbnormalLiveIn = 0;
      if (MI.isCall())
        AbnormalLiveIn |= EHSuccLiveIn;
      if (MI.getOpcode() == TargetOpcode::INLINEASM_BR)
        AbnormalLiveIn |= EHSuccLiveIn | AsmBrSuccLiveIn;
      if (AbnormalLiveIn) {
        for (unsigned P = 0; P != NumTrackedGPRs; ++P)
          if (((AbnormalLiveIn >> P) & 1u) && State[P] >= 0)
            Loads[State[P]].HasEscape = true;
      }

      // Inspect uses before clobbering defs so a self-overwriting load (such
      // as `ldr x0, [x0, #0]`, where `x0` is both base and destination) has
      // `UseCount == 1` and is recorded as a foldable user before `x0`'s state
      // is cleared. By contrast, `str x0, [x0]` has `UseCount == 2` (stored
      // value plus base address) and conservatively sets `HasEscape = true`.
      for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
        int32_t LoadId = State[P];
        if (LoadId < 0)
          continue;

        unsigned UseCount = 0;
        for (const MachineOperand &MO : MI.operands()) {
          if (MO.isReg() && MO.getReg().isValid() && MO.isUse() &&
              !MO.isUndef() && TRI->regsOverlap(MO.getReg(), TrackedGPR64[P]))
            ++UseCount;
        }
        if (UseCount == 0)
          continue;

        GotLoadNode &LN = Loads[LoadId];
        uint8_t ScaleShift = 0;
        if (UseCount == 1 &&
            isFoldableLo12Use(MI, TrackedGPR64[P], ScaleShift)) {
          LN.Users.push_back({&MI, ScaleShift});
        } else {
          LN.HasEscape = true;
        }
      }

      // Advance `State` past `MI`'s clobbers and defs, then re-seed if `MI` is
      // itself an active GOT `LDRXui`.
      for (const MachineOperand &MO : MI.operands()) {
        if (MO.isRegMask()) {
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (MO.clobbersPhysReg(TrackedGPR64[P]))
              State[P] = LatticeOther;
          continue;
        }
        if (MO.isReg() && MO.getReg().isValid() && MO.isDef()) {
          Register Reg = MO.getReg();
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (TRI->regsOverlap(Reg, TrackedGPR64[P]))
              State[P] = LatticeOther;
        }
      }
      auto It = LoadByMI.find(&MI);
      if (It != LoadByMI.end() && ActiveLoadToAdrp.contains(It->second))
        State[Loads[It->second].RegIdx] = static_cast<int32_t>(It->second);
    }
  }

  // Phase 3: Attach `.Ldls_got_page*` / `.Ldls_got_load*` pre-instruction
  // marker symbols and rewrite operands to `:dls_got_lo12:` / `:dls_lo12:`.
  MCContext &Ctx = MF.getContext();
  bool AnyChanged = false;
  bool CheckedDebugValues = false;
  bool HasDebugValues = false;
  SmallVector<uint32_t, 16> DebugLiveIn;

  auto InvalidateDbgUsers = [&](MachineInstr &DefMI, unsigned RegIdx) {
    if (!CheckedDebugValues) {
      CheckedDebugValues = true;
      for (const MachineBasicBlock &MBB : MF) {
        for (const MachineInstr &MI : MBB) {
          if (MI.isDebugValue()) {
            HasDebugValues = true;
            break;
          }
        }
        if (HasDebugValues)
          break;
      }
      if (HasDebugValues)
        computeBackwardGPRLiveness(MF, *TRI, DebugLiveIn,
                                   /*IncludeDebugValues=*/true);
    }
    if (HasDebugValues)
      invalidateReachableDebugValues(MF, DefMI, TrackedGPR64[RegIdx], RegIdx,
                                     *TRI, DebugLiveIn);
  };

  for (AdrpCandidate &AC : AdrpCands) {
    if (!AC.Eligible)
      continue;

    // Skip candidates whose loads are all completely unused.
    bool AnyLiveLoad = false;
    for (uint32_t LoadIdx : AC.LoadIndices)
      if (Loads[LoadIdx].HasEscape || !Loads[LoadIdx].Users.empty())
        AnyLiveLoad = true;
    if (!AnyLiveLoad)
      continue;

    MCSymbol *PageSym = Ctx.createNamedTempSymbol("dls_got_page");
    AC.AdrpMI->setPreInstrSymbol(MF, PageSym);
    // Invalidate `DBG_VALUE` users of the `ADRP` page register since primary
    // non-DLS folding rewrites the `ADRP` into `nop`.
    InvalidateDbgUsers(*AC.AdrpMI, AC.RegIdx);

    for (uint32_t LoadIdx : AC.LoadIndices) {
      GotLoadNode &LN = Loads[LoadIdx];
      LN.LoadMI->getOperand(2).ChangeToMCSymbol(PageSym,
                                                AArch64II::MO_DLS_GOT_LO12);
      LN.LoadMI->getOperand(2).setOffset(0);

      MCSymbol *LoadSym = Ctx.createNamedTempSymbol("dls_got_load");
      LN.LoadMI->setPreInstrSymbol(MF, LoadSym);

      if (!LN.HasEscape && !LN.Users.empty()) {
        // All uses are foldable 12-bit offset instructions: fold directly into
        // each user with its unscaled byte offset as the relocation addend.
        // Invalidate `DBG_VALUE` users of the loaded register because anchor
        // sharing or primary non-DLS folding changes the register's runtime
        // value from `&GV` to an anchor or page address.
        InvalidateDbgUsers(*LN.LoadMI, LN.RegIdx);
        for (const FoldableLo12Use &Use : LN.Users) {
          MachineOperand &ImmMO = Use.MI->getOperand(2);
          int64_t ByteOff = ImmMO.getImm() << Use.ScaleShift;
          ImmMO.ChangeToMCSymbol(LoadSym, AArch64II::MO_DLS_LO12);
          ImmMO.setOffset(ByteOff);
        }
      } else {
        // The pointer escapes (or has no foldable users): materialize an
        // explicit self-`ADDXri PtrReg, PtrReg, #:dls_lo12:LoadSym, #0` right
        // after the GOT load so every downstream use receives the adjusted
        // address. Preserve any `Dead` flag on the new def and clear it on the
        // `LDRXui` def; the linker folds this add to `nop` if the final offset
        // is zero.
        MCPhysReg PtrReg = TrackedGPR64[LN.RegIdx];
        bool WasDead = LN.LoadMI->getOperand(0).isDead();
        LN.LoadMI->getOperand(0).setIsDead(false);
        RegState DefFlags = RegState::Define;
        if (WasDead)
          DefFlags |= RegState::Dead;
        BuildMI(*LN.LoadMI->getParent(), std::next(LN.LoadMI->getIterator()),
                LN.LoadMI->getDebugLoc(), TII->get(AArch64::ADDXri))
            .addReg(PtrReg, DefFlags)
            .addReg(PtrReg, RegState::Kill)
            .add(
                MachineOperand::CreateMCSymbol(LoadSym, AArch64II::MO_DLS_LO12))
            .addImm(0);
      }
    }
    AnyChanged = true;
  }

  return AnyChanged;
}

bool AArch64DlsGotRelaxationLegacy::runOnMachineFunction(MachineFunction &MF) {
  return runAArch64DlsGotRelaxation(MF);
}

PreservedAnalyses
AArch64DlsGotRelaxationPass::run(MachineFunction &MF,
                                 MachineFunctionAnalysisManager &) {
  return runAArch64DlsGotRelaxation(MF)
             ? getMachineFunctionPassPreservedAnalyses()
                   .preserveSet<CFGAnalyses>()
             : PreservedAnalyses::all();
}
