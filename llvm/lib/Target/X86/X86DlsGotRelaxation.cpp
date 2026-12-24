//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Marks x86-64 PIC GOT loads of Dynamically Linked Storage (DLS) candidate
/// globals and tags dependent displacement operands with `@DLS`
/// (`R_X86_64_DLS_DISP32`) so the static linker can share GOT anchor slots
/// across translation units or fold non-DLS accesses to PC-relative addressing.
///
//===----------------------------------------------------------------------===//
//
// This post-RA pre-emit pass runs in `addPreEmitPass2()` (after register
// allocation, instruction fixups, EVEX compression, `LiveDebugValues`,
// `MachineOutliner`, and `BasicBlockSectionsPass`, and before emission) so that
// all debug-value propagation, outlining, and basic-block section assignments
// are finalized before marker labels and `@DLS` operands are attached.
//
// For each eligible x86-64 ELF PIC GOT load (`movq sym@GOTPCREL(%rip), %rPtr`)
// targeting a DLS candidate global:
//
//   1. Attach a unique assembler-local pre-instruction label
//      (`.Ldls_got_load*`).
//   2. Compute reaching definitions of tracked 64-bit GPRs across the CFG
//      (pruned by backward liveness so dead merges do not cause false escapes).
//   3. If every reaching use of `%rPtr` is a single foldable `[%rPtr + disp32]`
//      memory/LEA operand, rewrite each displacement operand to
//      `disp@DLS(%rPtr)` (`MO_DLS` / `R_X86_64_DLS_DISP32`) referencing the
//      marker label. The linker can then point the GOT load at a shared
//      `GOT[anchor_k]` slot and fold the intra-PT_DLS delta into each `disp32`,
//      or fold non-DLS accesses directly to `(%rip)`.
//   4. Otherwise (if `%rPtr` escapes via an unsupported instruction, multiple
//      uses in one instruction, a partial 8-/16-bit subregister write, or a
//      live CFG join with a different definition), materialize the true address
//      immediately after the GOT load with a flag-preserving self-LEA:
//        `leaq .Ldls_got_load*@DLS(%rPtr), %rPtr`
//      Using `LEA` preserves live `EFLAGS`, and when the linker assigns a zero
//      anchor delta it can fold the self-LEA to a multi-byte NOP.
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/X86BaseInfo.h"
#include "X86.h"
#include "X86InstrInfo.h"
#include "X86Subtarget.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineFunctionAnalysisManager.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachinePassManager.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCSymbol.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Target/TargetMachine.h"
#include <array>
#include <cstdint>

using namespace llvm;

#define DEBUG_TYPE "x86-dls-got-relaxation"
#define PASS_NAME "X86 DLS GOT Relaxation"

static cl::opt<bool> EnableX86DlsRelaxMarkers(
    "x86-dls-relax-markers", cl::Hidden, cl::init(true),
    cl::desc("Emit ELF DLS GOT relaxation markers and @DLS relocations"));

namespace {

// All 15 non-RSP 64-bit general-purpose registers tracked by the dataflow
// analysis. RSP is excluded because GOT loads do not target the stack pointer.
constexpr unsigned NumTrackedGPRs = 15;
constexpr std::array<MCPhysReg, NumTrackedGPRs> TrackedGPR64 = {
    X86::RAX, X86::RCX, X86::RDX, X86::RBX, X86::RBP,
    X86::RSI, X86::RDI, X86::R8,  X86::R9,  X86::R10,
    X86::R11, X86::R12, X86::R13, X86::R14, X86::R15,
};

// Three-level flat lattice for forward reaching-definition analysis:
//   - LatticeBot (-1): unreached or dead at block entry (meet identity).
//   - 0 .. Cands.size()-1: uniquely defined by that GotLoadCandidate index.
//   - LatticeOther (-2): non-candidate def, clobber, or conflicting join.
constexpr int32_t LatticeBot = -1;
constexpr int32_t LatticeOther = -2;
using LatticeState = std::array<int32_t, NumTrackedGPRs>;

// A dependent instruction whose memory/LEA displacement operand at `DispOpIdx`
// can be tagged with `MO_DLS` referencing the root GOT load's marker symbol.
struct FoldableDispUse {
  MachineInstr *MI = nullptr;
  unsigned DispOpIdx = 0;
};

// Per-GOT-load tracking record collected during discovery and populated by the
// converged reaching-definitions scan.
struct GotLoadCandidate {
  MachineInstr *LoadMI = nullptr;
  unsigned RegIdx = 0;
  // Set if any reaching use cannot be directly rewritten to `@DLS`, requiring a
  // self-LEA materialization immediately after `LoadMI`.
  bool HasEscape = false;
  SmallVector<FoldableDispUse, 4> Users;
  // Debug-value instructions referencing the loaded register while the GOT load
  // reaches them; invalidated when direct folding changes or removes the value.
  SmallVector<MachineInstr *, 2> DebugUsers;
};

class X86DlsGotRelaxationLegacy : public MachineFunctionPass {
public:
  static char ID;

  X86DlsGotRelaxationLegacy() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override { return PASS_NAME; }

protected:
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
    MachineFunctionPass::getAnalysisUsage(AU);
  }

  bool runOnMachineFunction(MachineFunction &MF) override;
};

} // end anonymous namespace

char X86DlsGotRelaxationLegacy::ID = 0;

INITIALIZE_PASS(X86DlsGotRelaxationLegacy, DEBUG_TYPE, PASS_NAME, false, false)

FunctionPass *llvm::createX86DlsGotRelaxationLegacyPass() {
  return new X86DlsGotRelaxationLegacy();
}

// Map a physical 64-bit GPR to its index in `TrackedGPR64`, or -1 if untracked
// (for example RSP, subregisters, or APX extended registers R16..R31).
static int getTrackedRegIdx(Register Reg) {
  for (unsigned I = 0; I != NumTrackedGPRs; ++I)
    if (Reg == TrackedGPR64[I])
      return static_cast<int>(I);
  return -1;
}

// Metadata instructions emit no machine bytes and do not affect register state.
static bool isNonCodeMetaInstr(const MachineInstr &MI) {
  return MI.isDebugInstr() || MI.isCFIInstruction() || MI.isPseudoProbe();
}

// Meet operator on the flat reaching-definitions lattice.
static int32_t meetValue(int32_t LHS, int32_t RHS) {
  if (LHS == LatticeBot)
    return RHS;
  if (RHS == LatticeBot || LHS == RHS)
    return LHS;
  return LatticeOther;
}

/// Check whether \p MI uses \p BaseGPR as the base register of a standard
/// unsegmented ModRM displacement memory/LEA operand whose immediate
/// displacement fits in [-2^30, 2^30 - 1] (leaving headroom for positive linker
/// anchor deltas within signed 32-bit `disp32`). Callers must separately verify
/// that \p MI has no other uses of \p BaseGPR (e.g., as an index or data
/// operand).
static bool isFoldableDispUse(MachineInstr &MI, MCPhysReg BaseGPR,
                              unsigned &DispOpIdx) {
  // Exclude control-flow transfers, bundles, and inline asm whose encodings or
  // semantics are not safe to rewrite with `@DLS`.
  if (MI.isInlineAsm() || MI.isBundled() || MI.isCall() || MI.isBranch() ||
      MI.isReturn() || MI.isTerminator())
    return false;

  // Exclude pseudo-instructions and EVEX-encoded instructions (which may use
  // compressed disp8*N scaling or APX/AVX-512 forms incompatible with plain
  // 32-bit `R_X86_64_DLS_DISP32` patching).
  const MCInstrDesc &Desc = MI.getDesc();
  uint64_t TSFlags = Desc.TSFlags;
  if (X86II::isPseudo(TSFlags) ||
      (TSFlags & X86II::EncodingMask) == X86II::EVEX ||
      (TSFlags & X86II::ExplicitOpPrefixMask) == X86II::ExplicitEVEXPrefix)
    return false;

  int MemOp = X86II::getMemoryOperandNo(TSFlags);
  if (MemOp < 0)
    return false;

  unsigned MemIdx = static_cast<unsigned>(MemOp) + X86II::getOperandBias(Desc);
  if (MemIdx + X86::AddrNumOperands > MI.getNumOperands())
    return false;

  const MachineOperand &BaseMO = MI.getOperand(MemIdx + X86::AddrBaseReg);
  const MachineOperand &DispMO = MI.getOperand(MemIdx + X86::AddrDisp);
  const MachineOperand &SegMO = MI.getOperand(MemIdx + X86::AddrSegmentReg);
  if (!BaseMO.isReg() || BaseMO.getReg() != BaseGPR)
    return false;
  if (!SegMO.isReg() || SegMO.getReg() != X86::NoRegister)
    return false;
  if (!DispMO.isImm())
    return false;

  int64_t Disp = DispMO.getImm();
  if (!isInt<31>(Disp))
    return false;

  DispOpIdx = MemIdx + X86::AddrDisp;
  return true;
}

// Compute the bitmask of tracked 64-bit GPRs clobbered by a regmask or any
// overlapping register definition in `MI`.
static uint32_t getClobberedTrackedRegs(const MachineInstr &MI,
                                        const TargetRegisterInfo &TRI) {
  uint32_t Mask = 0;
  for (const MachineOperand &MO : MI.operands()) {
    if (MO.isRegMask()) {
      for (unsigned P = 0; P != NumTrackedGPRs; ++P)
        if (MO.clobbersPhysReg(TrackedGPR64[P]))
          Mask |= (uint32_t(1) << P);
      continue;
    }
    if (MO.isReg() && MO.getReg().isValid() && MO.isDef()) {
      Register Reg = MO.getReg();
      for (unsigned P = 0; P != NumTrackedGPRs; ++P)
        if (TRI.regsOverlap(Reg, TrackedGPR64[P]))
          Mask |= (uint32_t(1) << P);
    }
  }
  return Mask;
}

// Compute a backward liveness bitmask (`LiveIn[BB]`, indexed by `TrackedGPR64`)
// so the forward reaching-definitions pass ignores registers that are dead at
// CFG join points and avoids spurious `HasEscape` fallbacks. Also models
// mid-block abnormal transfers from throwing calls to EH pads and from
// `INLINEASM_BR` to its indirect targets.
static void computeBackwardGPRLiveness(const MachineFunction &MF,
                                       const TargetRegisterInfo &TRI,
                                       SmallVectorImpl<uint32_t> &LiveIn) {
  const unsigned NumBBs = MF.getNumBlockIDs();
  SmallVector<uint32_t, 16> Gen(NumBBs, 0);
  SmallVector<uint32_t, 16> Kill(NumBBs, 0);
  SmallVector<uint32_t, 16> PreCallKill(NumBBs, ~uint32_t(0));
  SmallVector<uint32_t, 16> PreAsmBrKill(NumBBs, ~uint32_t(0));
  LiveIn.assign(NumBBs, 0);
  SmallVector<uint32_t, 16> LiveOut(NumBBs, 0);

  // Summarize per-block upward-exposed uses (`Gen`) and full kills (`Kill`).
  for (const MachineBasicBlock &MBB : MF) {
    unsigned BBNum = MBB.getNumber();
    uint32_t CurLive = 0;
    uint32_t CurKill = 0;
    for (const MachineInstr &MI : llvm::reverse(MBB)) {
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
        // Only a full 64-bit def kills the tracked register here; partial
        // subregister defs conservatively leave liveness intact.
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

    // For blocks with EH-pad or `INLINEASM_BR` indirect-target successors,
    // record kills occurring strictly before the earliest throwing call or
    // `INLINEASM_BR` so post-call kills do not mask liveness into the abnormal
    // edge.
    bool HasEHSucc = false;
    bool HasAsmBrSucc = false;
    for (const MachineBasicBlock *Succ : MBB.successors()) {
      HasEHSucc |= Succ->isEHPad();
      HasAsmBrSucc |= Succ->isInlineAsmBrIndirectTarget();
    }
    if (HasEHSucc || HasAsmBrSucc) {
      uint32_t RunningKill = 0;
      bool FoundCall = false;
      bool FoundAsmBr = false;
      for (const MachineInstr &MI : MBB) {
        if (isNonCodeMetaInstr(MI))
          continue;
        if (HasEHSucc && !FoundCall && MI.isCall()) {
          uint32_t CallMaskKill = 0;
          for (const MachineOperand &MO : MI.operands()) {
            if (!MO.isRegMask())
              continue;
            for (unsigned P = 0; P != NumTrackedGPRs; ++P)
              if (MO.clobbersPhysReg(TrackedGPR64[P]))
                CallMaskKill |= (uint32_t(1) << P);
          }
          PreCallKill[BBNum] = RunningKill | CallMaskKill;
          FoundCall = true;
        }
        if (!FoundAsmBr && MI.getOpcode() == TargetOpcode::INLINEASM_BR) {
          PreAsmBrKill[BBNum] = RunningKill;
          FoundAsmBr = true;
        }
        if ((!HasEHSucc || FoundCall) && (!HasAsmBrSucc || FoundAsmBr))
          break;
        for (const MachineOperand &MO : MI.operands()) {
          if (MO.isRegMask()) {
            for (unsigned P = 0; P != NumTrackedGPRs; ++P)
              if (MO.clobbersPhysReg(TrackedGPR64[P]))
                RunningKill |= (uint32_t(1) << P);
            continue;
          }
          if (MO.isReg() && MO.getReg().isValid() && MO.isDef()) {
            Register Reg = MO.getReg();
            for (unsigned P = 0; P != NumTrackedGPRs; ++P)
              if (Reg == TrackedGPR64[P])
                RunningKill |= (uint32_t(1) << P);
          }
        }
      }
    }
  }

  // Standard backward dataflow fixed point with mid-block abnormal edges.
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
      uint32_t In = Gen[BBNum] | (Out & ~Kill[BBNum]) |
                    (EHOut & ~PreCallKill[BBNum]) |
                    ((EHOut | AsmBrOut) & ~PreAsmBrKill[BBNum]);
      if (Out != LiveOut[BBNum] || In != LiveIn[BBNum]) {
        LiveOut[BBNum] = Out;
        LiveIn[BBNum] = In;
        Changed = true;
      }
    }
  }
}

// Run an unmasked forward reachability pass over `Cands` to collect every
// `DBG_VALUE` instruction (including cross-block debug values after the last
// real use) reachable from a candidate GOT load without its register being
// clobbered.
static void
collectDebugUsers(MachineFunction &MF, const TargetRegisterInfo &TRI,
                  SmallVectorImpl<GotLoadCandidate> &Cands,
                  const DenseMap<const MachineInstr *, uint32_t> &CandByMI) {
  const unsigned NumBBs = MF.getNumBlockIDs();
  const unsigned NumCands = Cands.size();

  std::array<BitVector, NumTrackedGPRs> CandsByReg;
  for (BitVector &BV : CandsByReg)
    BV.resize(NumCands);
  for (unsigned I = 0; I != NumCands; ++I)
    CandsByReg[Cands[I].RegIdx].set(I);

  SmallVector<BitVector, 16> Gen(NumBBs, BitVector(NumCands));
  SmallVector<BitVector, 16> Kill(NumBBs, BitVector(NumCands));
  SmallVector<bool, 16> HasDbgInBB(NumBBs, false);

  for (const MachineBasicBlock &MBB : MF) {
    unsigned BBNum = MBB.getNumber();
    BitVector &BBGen = Gen[BBNum];
    BitVector &BBKill = Kill[BBNum];
    for (const MachineInstr &MI : MBB) {
      if (MI.isDebugValue()) {
        HasDbgInBB[BBNum] = true;
        continue;
      }
      if (isNonCodeMetaInstr(MI))
        continue;
      uint32_t Clobbered = getClobberedTrackedRegs(MI, TRI);
      for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
        if (!((Clobbered >> P) & 1u))
          continue;
        BBKill |= CandsByReg[P];
        BBGen.reset(CandsByReg[P]);
      }
      if (auto It = CandByMI.find(&MI); It != CandByMI.end())
        BBGen.set(It->second);
    }
  }

  SmallVector<BitVector, 16> ReachIn(NumBBs, BitVector(NumCands));
  SmallVector<BitVector, 16> ReachOut(NumBBs, BitVector(NumCands));
  BitVector TmpIn(NumCands);
  BitVector TmpOut(NumCands);

  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (const MachineBasicBlock &MBB : MF) {
      unsigned BBNum = MBB.getNumber();
      TmpIn.reset();
      for (const MachineBasicBlock *Pred : MBB.predecessors())
        TmpIn |= ReachOut[Pred->getNumber()];
      TmpOut = TmpIn;
      TmpOut.reset(Kill[BBNum]);
      TmpOut |= Gen[BBNum];
      if (TmpIn != ReachIn[BBNum] || TmpOut != ReachOut[BBNum]) {
        ReachIn[BBNum] = TmpIn;
        ReachOut[BBNum] = TmpOut;
        Changed = true;
      }
    }
  }

  for (MachineBasicBlock &MBB : MF) {
    unsigned BBNum = MBB.getNumber();
    if (!HasDbgInBB[BBNum])
      continue;
    BitVector CurReach = ReachIn[BBNum];
    for (MachineInstr &MI : MBB) {
      if (MI.isDebugValue()) {
        if (CurReach.none())
          continue;
        uint32_t UsedRegs = 0;
        for (const MachineOperand &MO : MI.debug_operands()) {
          if (!MO.isReg() || !MO.getReg().isValid())
            continue;
          Register Reg = MO.getReg();
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (TRI.regsOverlap(Reg, TrackedGPR64[P]))
              UsedRegs |= (uint32_t(1) << P);
        }
        if (UsedRegs) {
          for (int CandId : CurReach.set_bits())
            if ((UsedRegs >> Cands[CandId].RegIdx) & 1u)
              Cands[CandId].DebugUsers.push_back(&MI);
        }
        continue;
      }
      if (isNonCodeMetaInstr(MI))
        continue;
      uint32_t Clobbered = getClobberedTrackedRegs(MI, TRI);
      for (unsigned P = 0; P != NumTrackedGPRs; ++P)
        if ((Clobbered >> P) & 1u)
          CurReach.reset(CandsByReg[P]);
      if (auto It = CandByMI.find(&MI); It != CandByMI.end())
        CurReach.set(It->second);
    }
  }
}

static bool runX86DlsGotRelaxation(MachineFunction &MF) {
  if (!EnableX86DlsRelaxMarkers)
    return false;

  // DLS relaxation applies only to LP64 x86-64 ELF PIC code when the module has
  // DLS enabled.
  const TargetMachine &TM = MF.getTarget();
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  if (!ST.is64Bit() || TM.getProgramPointerSize() != 8 ||
      !TM.getTargetTriple().isOSBinFormatELF() ||
      TM.getRelocationModel() != Reloc::PIC_)
    return false;

  const Module *M = MF.getFunction().getParent();
  if (!M || !M->getDls())
    return false;

  const X86InstrInfo *TII = ST.getInstrInfo();
  const TargetRegisterInfo *TRI = ST.getRegisterInfo();

  // Phase 1: Discover candidate GOT-load instructions
  // (`movq sym@GOTPCREL(%rip), %rPtr`) targeting DLS-eligible globals. Skip
  // bundled instructions and any instruction that already carries a
  // pre-instruction symbol.
  SmallVector<GotLoadCandidate, 8> Cands;
  DenseMap<const MachineInstr *, uint32_t> CandByMI;
  bool HasDebugValues = false;

  for (MachineBasicBlock &MBB : MF) {
    for (MachineInstr &MI : MBB) {
      if (MI.isDebugValue()) {
        HasDebugValues = true;
        continue;
      }
      if (MI.getOpcode() != X86::MOV64rm || MI.isBundled() ||
          MI.getPreInstrSymbol() != nullptr)
        continue;

      const MachineOperand &DstMO = MI.getOperand(0);
      const MachineOperand &BaseMO = MI.getOperand(1 + X86::AddrBaseReg);
      const MachineOperand &ScaleMO = MI.getOperand(1 + X86::AddrScaleAmt);
      const MachineOperand &IdxMO = MI.getOperand(1 + X86::AddrIndexReg);
      const MachineOperand &DispMO = MI.getOperand(1 + X86::AddrDisp);
      const MachineOperand &SegMO = MI.getOperand(1 + X86::AddrSegmentReg);

      if (!DstMO.isReg() || !BaseMO.isReg() || BaseMO.getReg() != X86::RIP ||
          !ScaleMO.isImm() || ScaleMO.getImm() != 1 || !IdxMO.isReg() ||
          IdxMO.getReg() != X86::NoRegister || !SegMO.isReg() ||
          SegMO.getReg() != X86::NoRegister || !DispMO.isGlobal() ||
          DispMO.getOffset() != 0)
        continue;

      unsigned TF = DispMO.getTargetFlags();
      if (TF != X86II::MO_GOTPCREL && TF != X86II::MO_GOTPCREL_NORELAX)
        continue;

      int RegIdx = getTrackedRegIdx(DstMO.getReg());
      if (RegIdx < 0)
        continue;

      if (!TM.mayUseDls(DispMO.getGlobal()))
        continue;

      uint32_t CandIdx = Cands.size();
      Cands.push_back({&MI, static_cast<unsigned>(RegIdx), false, {}, {}});
      CandByMI[&MI] = CandIdx;
    }
  }

  if (Cands.empty())
    return false;

  // Phase 2: Run backward liveness followed by forward reaching-definitions
  // analysis over the flat lattice to determine where each candidate GOT load
  // reaches uniquely.
  SmallVector<uint32_t, 16> LiveIn;
  computeBackwardGPRLiveness(MF, *TRI, LiveIn);

  const unsigned NumBBs = MF.getNumBlockIDs();
  LatticeState BotState;
  BotState.fill(LatticeBot);
  LatticeState OtherState;
  OtherState.fill(LatticeOther);

  SmallVector<LatticeState, 16> InStates(NumBBs, BotState);
  SmallVector<LatticeState, 16> OutStates(NumBBs, BotState);

  // Blocks that can be entered from outside the visible CFG (function entry,
  // EH landing pads, indirect-branch targets) start with unknown register
  // values (`LatticeOther`).
  auto IsPinnedOtherEntry = [&](const MachineBasicBlock &MBB) {
    return &MBB == &MF.front() || MBB.isEHPad() || MBB.hasAddressTaken() ||
           MBB.isInlineAsmBrIndirectTarget();
  };

  // Transfer function for one instruction: any regmask clobber or overlapping
  // register def (including 8-/16-/32-bit subregisters) kills the tracked
  // candidate, and a candidate GOT load installs its own index.
  auto StepInstruction = [&](const MachineInstr &MI, LatticeState &State) {
    if (isNonCodeMetaInstr(MI))
      return;
    uint32_t Clobbered = getClobberedTrackedRegs(MI, *TRI);
    for (unsigned P = 0; P != NumTrackedGPRs; ++P)
      if ((Clobbered >> P) & 1u)
        State[P] = LatticeOther;
    auto It = CandByMI.find(&MI);
    if (It != CandByMI.end()) {
      uint32_t CandIdx = It->second;
      State[Cands[CandIdx].RegIdx] = static_cast<int32_t>(CandIdx);
    }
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
            // Do not propagate candidates across basic-block section
            // boundaries: R_X86_64_DLS_DISP32 requires the marker label and
            // its dependent uses to reside in the same section.
            int32_t PredVal = Pred->getSectionID() == MBB.getSectionID()
                                  ? OutStates[Pred->getNumber()][P]
                                  : LatticeOther;
            Val = meetValue(Val, PredVal);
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

  // Phase 3: Record any live CFG join disagreement as an escape on all
  // participating GOT loads. If a register is live-in to `MBB` and its merged
  // state is `LatticeOther`, any predecessor supplying a candidate GOT load
  // must materialize the true target address before the join.
  for (const MachineBasicBlock &MBB : MF) {
    unsigned BBNum = MBB.getNumber();
    uint32_t LiveMask = LiveIn[BBNum];
    for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
      if (!((LiveMask >> P) & 1u) || InStates[BBNum][P] != LatticeOther)
        continue;
      for (const MachineBasicBlock *Pred : MBB.predecessors()) {
        int32_t PredVal = OutStates[Pred->getNumber()][P];
        if (PredVal >= 0)
          Cands[PredVal].HasEscape = true;
      }
    }
  }

  // Phase 4: Single linear scan over converged block-entry states to classify
  // every reaching use of each candidate GOT load, including abnormal mid-block
  // transfers from throwing calls to EH pads and from `INLINEASM_BR` to
  // indirect targets.
  for (MachineBasicBlock &MBB : MF) {
    uint32_t EHSuccLiveIn = 0;
    uint32_t InlineAsmBrSuccLiveIn = 0;
    for (const MachineBasicBlock *Succ : MBB.successors()) {
      if (Succ->isEHPad())
        EHSuccLiveIn |= LiveIn[Succ->getNumber()];
      if (Succ->isInlineAsmBrIndirectTarget())
        InlineAsmBrSuccLiveIn |= LiveIn[Succ->getNumber()];
    }

    LatticeState State = InStates[MBB.getNumber()];
    for (MachineInstr &MI : MBB) {
      if (isNonCodeMetaInstr(MI))
        continue;

      if (EHSuccLiveIn && MI.isCall()) {
        uint32_t CallMaskKill = 0;
        for (const MachineOperand &MO : MI.operands()) {
          if (!MO.isRegMask())
            continue;
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (MO.clobbersPhysReg(TrackedGPR64[P]))
              CallMaskKill |= (uint32_t(1) << P);
        }
        uint32_t PreservedEHLiveIn = EHSuccLiveIn & ~CallMaskKill;
        for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
          int32_t CandId = State[P];
          if (CandId >= 0 && ((PreservedEHLiveIn >> P) & 1u))
            Cands[CandId].HasEscape = true;
        }
      }
      if (MI.getOpcode() == TargetOpcode::INLINEASM_BR) {
        uint32_t BranchLiveIn = EHSuccLiveIn | InlineAsmBrSuccLiveIn;
        for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
          int32_t CandId = State[P];
          if (CandId >= 0 && ((BranchLiveIn >> P) & 1u))
            Cands[CandId].HasEscape = true;
        }
      }

      for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
        int32_t CandId = State[P];
        if (CandId < 0)
          continue;

        unsigned UseCount = 0;
        bool PartialDef = false;
        for (const MachineOperand &MO : MI.operands()) {
          if (!MO.isReg() || !MO.getReg().isValid() ||
              !TRI->regsOverlap(MO.getReg(), TrackedGPR64[P]))
            continue;
          if (MO.isUse() && !MO.isUndef())
            ++UseCount;
          // On x86-64, writing a 32-bit subregister zero-extends and fully
          // overwrites the 64-bit GPR, whereas writing an 8- or 16-bit
          // subregister preserves the upper bits and therefore implicitly
          // depends on the live pointer value.
          if (MO.isDef() && !X86::GR64RegClass.contains(MO.getReg()) &&
              !X86::GR32RegClass.contains(MO.getReg())) {
            PartialDef = true;
          }
        }
        if (PartialDef)
          Cands[CandId].HasEscape = true;
        if (UseCount == 0)
          continue;

        GotLoadCandidate &Cand = Cands[CandId];
        unsigned DispOpIdx = 0;
        // Require exactly one overlapping use so instructions that also read
        // the register as an index, stored value, or source operand escape.
        if (UseCount == 1 &&
            isFoldableDispUse(MI, TrackedGPR64[P], DispOpIdx)) {
          Cand.Users.push_back({&MI, DispOpIdx});
        } else {
          Cand.HasEscape = true;
        }
      }

      StepInstruction(MI, State);
    }
  }

  if (HasDebugValues)
    collectDebugUsers(MF, *TRI, Cands, CandByMI);

  // Phase 5: Attach unique `.Ldls_got_load*` marker labels to each live
  // candidate GOT load and either rewrite all foldable users to `@DLS` or
  // insert a flag-preserving self-LEA for escaping loads.
  MCContext &Ctx = MF.getContext();
  bool AnyChanged = false;

  for (GotLoadCandidate &Cand : Cands) {
    if (!Cand.HasEscape && Cand.Users.empty())
      continue;

    MCSymbol *LoadSym = Ctx.createNamedTempSymbol("dls_got_load");
    Cand.LoadMI->setPreInstrSymbol(MF, LoadSym);

    if (!Cand.HasEscape) {
      // Direct folding may leave `PtrReg` holding an anchor address or remove
      // the GOT load entirely, so debug values describing `PtrReg` are stale.
      for (MachineInstr *DbgMI : Cand.DebugUsers)
        DbgMI->setDebugValueUndef();
      for (const FoldableDispUse &Use : Cand.Users) {
        MachineOperand &DispMO = Use.MI->getOperand(Use.DispOpIdx);
        int64_t ByteOff = DispMO.getImm();
        DispMO.ChangeToMCSymbol(LoadSym, X86II::MO_DLS);
        DispMO.setOffset(ByteOff);
      }
    } else {
      // Insert `leaq .Ldls_got_load...@DLS(%rPtr), %rPtr` immediately after
      // the GOT load so downstream escaping uses always see the true target
      // address without clobbering EFLAGS.
      MCPhysReg PtrReg = TrackedGPR64[Cand.RegIdx];
      Cand.LoadMI->getOperand(0).setIsDead(false);
      BuildMI(*Cand.LoadMI->getParent(), std::next(Cand.LoadMI->getIterator()),
              Cand.LoadMI->getDebugLoc(), TII->get(X86::LEA64r), PtrReg)
          .addReg(PtrReg, RegState::Kill)
          .addImm(1)
          .addReg(X86::NoRegister)
          .addSym(LoadSym, X86II::MO_DLS)
          .addReg(X86::NoRegister);
    }
    AnyChanged = true;
  }

  return AnyChanged;
}

bool X86DlsGotRelaxationLegacy::runOnMachineFunction(MachineFunction &MF) {
  return runX86DlsGotRelaxation(MF);
}

PreservedAnalyses
X86DlsGotRelaxationPass::run(MachineFunction &MF,
                             MachineFunctionAnalysisManager &) {
  return runX86DlsGotRelaxation(MF) ? getMachineFunctionPassPreservedAnalyses()
                                          .preserveSet<CFGAnalyses>()
                                    : PreservedAnalyses::all();
}
