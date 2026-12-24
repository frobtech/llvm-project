//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Marks RISC-V ELF PIC GOT accesses (`auipc` + `ld`/`lw`) for Dynamically
/// Linked Storage (DLS) candidate globals and tags dependent 12-bit offset
/// accesses with `%dls_lo(...)` so the static linker can share `+0x800`-biased
/// GOT anchor slots across translation units or fold non-DLS accesses to
/// direct PC-relative addressing.
///
//===----------------------------------------------------------------------===//

//===----------------------------------------------------------------------===//
//
// Architectural overview
// ----------------------
// This post-register-allocation pass runs during pre-emit lowering (in
// RISCVPassConfig::addPreEmitPass / RISCVCodeGenPassBuilder::addPreEmitPass,
// after RISCVIndirectBranchTracking and before BranchRelaxation and
// RISCVMakeCompressible). Running at this point ensures that physical
// registers and `AUIPC` + `LD`/`LW` GOT sequences are final, while still
// preceding BranchRelaxation (so inserted self-`ADDI` instructions are counted
// in branch-range calculations) and instruction compression (converting an
// immediate operand to an `MO_DLS_LO` symbol operand prevents MC from
// compressing the user into a 16-bit `C.*` instruction that cannot carry an
// arbitrary 12-bit relocation).
//
// On ELF PIC with module DLS enabled, code generation emits:
//   .Lpcrel_hiN:
//     auipc Rd_hi, %got_pcrel_hi(G)
//     ld/lw Rt, %pcrel_lo(.Lpcrel_hiN)(Rd_hi)   // one or more loads
//     <use> ..., imm(Rt)                        // dependent 12-bit offset uses
//
// For each DLS-eligible global `G`, this pass:
//   1. Discovers `AUIPC` (`MO_GOT_HI`) candidates and tracks their `Rd_hi`
//      registers via forward dataflow to verify that every live use is a
//      pointer-sized GOT load (`LD` on RV64, `LW` on RV32) referencing the
//      `AUIPC`'s pre-instruction label. One `AUIPC` may feed multiple loads.
//   2. Tracks each paired GOT load's destination register `Rt` via forward
//      dataflow to classify all reaching uses as either foldable 32-bit I/S-
//      type 12-bit offset instructions or escaping/unsupported uses.
//   3. Attaches unique assembler-local `.Ldls_got_hi*` and `.Ldls_got_load*`
//      pre-instruction `MCSymbol` markers, retargets each GOT load's
//      `%pcrel_lo` to the new `.Ldls_got_hi*` marker, and either rewrites each
//      foldable user's immediate to `%dls_lo(.Ldls_got_load* + imm)` or
//      materializes a self-`ADDI Rt, Rt, %dls_lo(.Ldls_got_load*)` immediately
//      after the GOT load when `Rt` escapes or has no foldable users.
//
// MachineOutliner interaction:
//   RISCVInstrInfo::getOutliningTypeImpl marks any instruction with a
//   `.Ldls_got_*` pre-instruction symbol or an `MO_DLS_LO` operand as
//   `outliner::InstrType::Illegal`. Outlining part of a marked group would
//   separate the `AUIPC`, GOT load, or `%dls_lo` user across functions or
//   sections and break the same-section local marker linkage required by LLD.
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/RISCVBaseInfo.h"
#include "RISCV.h"
#include "RISCVInstrInfo.h"
#include "RISCVSubtarget.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineFunctionAnalysisManager.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachinePassManager.h"
#include "llvm/CodeGen/TargetOpcodes.h"
#include "llvm/IR/DebugInfoMetadata.h"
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

#define DEBUG_TYPE "riscv-dls-got-relaxation"
#define PASS_NAME "RISC-V DLS GOT Relaxation"

static cl::opt<bool> EnableRISCVDlsRelaxMarkers(
    "riscv-dls-relax-markers", cl::Hidden, cl::init(true),
    cl::desc("Emit ELF DLS GOT relaxation markers and %dls_lo relocations"));

namespace {

// Track all 31 allocatable GPRs (`X1` through `X31`), indexed 0..30 in
// bitmasks and lattice arrays. `X0` is excluded because writes to `X0` are
// discarded and it can never carry an `AUIPC` high part or GOT-loaded pointer.
constexpr unsigned NumTrackedGPRs = 31;
constexpr std::array<MCPhysReg, NumTrackedGPRs> TrackedGPR = {
    RISCV::X1,  RISCV::X2,  RISCV::X3,  RISCV::X4,  RISCV::X5,  RISCV::X6,
    RISCV::X7,  RISCV::X8,  RISCV::X9,  RISCV::X10, RISCV::X11, RISCV::X12,
    RISCV::X13, RISCV::X14, RISCV::X15, RISCV::X16, RISCV::X17, RISCV::X18,
    RISCV::X19, RISCV::X20, RISCV::X21, RISCV::X22, RISCV::X23, RISCV::X24,
    RISCV::X25, RISCV::X26, RISCV::X27, RISCV::X28, RISCV::X29, RISCV::X30,
    RISCV::X31,
};

// Three-level forward dataflow lattice values per tracked GPR:
//   - LatticeBot (-1): Unreached / dead (identity element for meet).
//   - >= 0: Uniquely holds the value defined by candidate index `id`.
//   - LatticeOther (-2): Unknown, clobbered, or merged from conflicting defs.
constexpr int32_t LatticeBot = -1;
constexpr int32_t LatticeOther = -2;
using LatticeState = std::array<int32_t, NumTrackedGPRs>;

struct FoldableLo12Use {
  MachineInstr *MI = nullptr;
};

// Represents one pointer-sized GOT load (`LD`/`LW`) fed by an AuipcCandidate.
struct GotLoadNode {
  MachineInstr *LoadMI = nullptr;
  // Index in TrackedGPR of the loaded pointer destination register.
  unsigned RegIdx = 0;
  // True if the loaded pointer reaches any non-foldable use or merges with a
  // different value on a live CFG edge, forcing self-ADDI materialization.
  bool HasEscape = false;
  // Dependent 32-bit I/S-type users eligible for `%dls_lo` operand rewriting.
  SmallVector<FoldableLo12Use, 4> Users;
};

// Represents one `AUIPC Rd_hi, %got_pcrel_hi(GV)` root candidate. A single
// `AUIPC` may feed multiple GotLoadNodes (recorded in LoadIndices).
struct AuipcCandidate {
  MachineInstr *AuipcMI = nullptr;
  const GlobalValue *GV = nullptr;
  // Original pre-instruction label referenced by `%pcrel_lo` operands.
  MCSymbol *OldHiSym = nullptr;
  // Index in TrackedGPR of the `AUIPC` destination register `Rd_hi`.
  unsigned RegIdx = 0;
  // False if `Rd_hi` reaches a non-GOT-load use, merges with another value on
  // a live path, or has unmatched `OldHiSym` references elsewhere in MF.
  bool Eligible = true;
  SmallVector<uint32_t, 2> LoadIndices;
};

class RISCVDlsGotRelaxationLegacy : public MachineFunctionPass {
public:
  static char ID;

  RISCVDlsGotRelaxationLegacy() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override { return PASS_NAME; }

protected:
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
    MachineFunctionPass::getAnalysisUsage(AU);
  }

  bool runOnMachineFunction(MachineFunction &MF) override;
};

} // end anonymous namespace

char RISCVDlsGotRelaxationLegacy::ID = 0;

INITIALIZE_PASS(RISCVDlsGotRelaxationLegacy, DEBUG_TYPE, PASS_NAME, false,
                false)

FunctionPass *llvm::createRISCVDlsGotRelaxationLegacyPass() {
  return new RISCVDlsGotRelaxationLegacy();
}

// Map physical GPR `X1`..`X31` to its 0..30 index in TrackedGPR, or -1 for
// `X0` or any non-GPR register.
static int getTrackedRegIdx(Register Reg) {
  for (unsigned I = 0; I != NumTrackedGPRs; ++I)
    if (Reg == TrackedGPR[I])
      return static_cast<int>(I);
  return -1;
}

// Meta-instructions emit no machine code and do not participate in register
// liveness or dataflow transfers.
static bool isNonCodeMetaInstr(const MachineInstr &MI) {
  return MI.isDebugInstr() || MI.isCFIInstruction() || MI.isPseudoProbe();
}

// Meet two lattice values at a CFG join: LatticeBot is the identity, matching
// candidate IDs stay intact, and any conflict collapses to LatticeOther.
static int32_t meetValue(int32_t LHS, int32_t RHS) {
  if (LHS == LatticeBot)
    return RHS;
  if (RHS == LatticeBot || LHS == RHS)
    return LHS;
  return LatticeOther;
}

// Return true if `Opcode` is an uncompressed 32-bit RISC-V I-type or S-type
// instruction whose operand 2 is a signed 12-bit byte offset added to base GPR
// operand 1 (`ADDI`, integer loads/stores, and FP loads/stores).
//
// Compressed `C.*` opcodes are intentionally excluded: compression runs later
// in MC emission, and compressed forms have smaller scaled immediate fields
// that cannot carry arbitrary signed 12-bit R_RISCV_DLS_LO12_{I,S} offsets.
// Once operand 2 is replaced by an `MO_DLS_LO` symbol operand, MC compression
// automatically leaves these instructions in 32-bit form.
static bool isFoldableRiscvLo12Opcode(unsigned Opcode, bool Is64Bit) {
  switch (Opcode) {
  case RISCV::ADDI:
  case RISCV::LB:
  case RISCV::LBU:
  case RISCV::LH:
  case RISCV::LHU:
  case RISCV::LW:
  case RISCV::FLH:
  case RISCV::FLW:
  case RISCV::FLD:
  case RISCV::FLQ:
  case RISCV::SB:
  case RISCV::SH:
  case RISCV::SW:
  case RISCV::FSH:
  case RISCV::FSW:
  case RISCV::FSD:
  case RISCV::FSQ:
    return true;
  case RISCV::LWU:
  case RISCV::LD:
  case RISCV::SD:
    return Is64Bit;
  default:
    return false;
  }
}

// Check whether `MI` can fold a linker-supplied `%dls_lo` offset into operand
// 2 using `BaseGPR` as operand 1. Inline assembly and bundled instructions are
// excluded because they cannot be safely rewritten individually, and immediates
// outside signed 12-bit range cannot be encoded in R_RISCV_DLS_LO12_{I,S}.
static bool isFoldableLo12Use(MachineInstr &MI, MCPhysReg BaseGPR,
                              bool Is64Bit) {
  if (MI.isInlineAsm() || MI.isBundled() ||
      !isFoldableRiscvLo12Opcode(MI.getOpcode(), Is64Bit))
    return false;
  if (MI.getNumOperands() < 3)
    return false;
  const MachineOperand &BaseMO = MI.getOperand(1);
  const MachineOperand &ImmMO = MI.getOperand(2);
  if (!BaseMO.isReg() || BaseMO.getReg() != BaseGPR || !ImmMO.isImm())
    return false;
  return isInt<12>(ImmMO.getImm());
}

// Compute per-block backward GPR liveness (`LiveIn` bitmasks over TrackedGPR).
// Knowing which registers are actually live at each block entry prevents the
// forward lattice from merging dead registers into LatticeOther at CFG joins,
// which would otherwise spuriously disqualify AUIPC candidates or mark GOT
// loads as escaped.
static void computeBackwardGPRLiveness(const MachineFunction &MF,
                                       const TargetRegisterInfo &TRI,
                                       SmallVectorImpl<uint32_t> &LiveIn) {
  const unsigned NumBBs = MF.getNumBlockIDs();
  SmallVector<uint32_t, 16> Gen(NumBBs, 0);
  SmallVector<uint32_t, 16> Kill(NumBBs, 0);
  LiveIn.assign(NumBBs, 0);
  SmallVector<uint32_t, 16> LiveOut(NumBBs, 0);

  // Summarize each block's upward-exposed uses (`Gen`) and overwritten
  // registers (`Kill`) by scanning instructions in reverse order.
  for (const MachineBasicBlock &MBB : MF) {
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
            if (MO.clobbersPhysReg(TrackedGPR[P]))
              InstrKill |= (uint32_t(1) << P);
          continue;
        }
        if (!MO.isReg() || !MO.getReg().isValid())
          continue;
        Register Reg = MO.getReg();
        if (MO.isDef()) {
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (Reg == TrackedGPR[P])
              InstrKill |= (uint32_t(1) << P);
        }
        if (MO.isUse() && !MO.isUndef()) {
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (TRI.regsOverlap(Reg, TrackedGPR[P]))
              InstrGen |= (uint32_t(1) << P);
        }
      }
      // Kill definitions before exposing uses so self-overwriting instructions
      // (such as `ld a0, 0(a0)`) still keep `a0` live above the instruction.
      CurLive = (CurLive & ~InstrKill) | InstrGen;
      CurKill |= InstrKill;
    }
    Gen[MBB.getNumber()] = CurLive;
    Kill[MBB.getNumber()] = CurKill;
  }

  // Standard backward fixed-point iteration across the CFG.
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (const MachineBasicBlock &MBB : llvm::reverse(MF)) {
      unsigned BBNum = MBB.getNumber();
      uint32_t Out = 0;
      for (const MachineBasicBlock *Succ : MBB.successors())
        Out |= LiveIn[Succ->getNumber()];
      uint32_t In = Gen[BBNum] | (Out & ~Kill[BBNum]);
      if (Out != LiveOut[BBNum] || In != LiveIn[BBNum]) {
        LiveOut[BBNum] = Out;
        LiveIn[BBNum] = In;
        Changed = true;
      }
    }
  }
}

// Compute a forward fixed-point dataflow solution tracking which candidate ID
// (identified by `LookupDef`) uniquely occupies each tracked GPR at every block
// entry (`InStates`) and exit (`OutStates`). When `RestrictToSingleBlock` is
// true, every block entry is pinned to LatticeOther so candidate definitions
// never propagate across basic-block boundaries.
template <typename DefLookupFn>
static void
computeForwardLattice(const MachineFunction &MF, const TargetRegisterInfo &TRI,
                      ArrayRef<uint32_t> LiveIn, bool RestrictToSingleBlock,
                      DefLookupFn LookupDef,
                      SmallVectorImpl<LatticeState> &InStates,
                      SmallVectorImpl<LatticeState> &OutStates) {
  const unsigned NumBBs = MF.getNumBlockIDs();
  LatticeState BotState;
  BotState.fill(LatticeBot);
  LatticeState OtherState;
  OtherState.fill(LatticeOther);

  InStates.assign(NumBBs, BotState);
  OutStates.assign(NumBBs, BotState);

  // Entry blocks, EH pads, address-taken blocks, and inlineasm_br targets may
  // receive arbitrary register values from outside normal CFG predecessors, so
  // pin them to LatticeOther (and pin all blocks when restricting to a single
  // basic block).
  auto IsPinnedOtherEntry = [&](const MachineBasicBlock &MBB) {
    return RestrictToSingleBlock || &MBB == &MF.front() || MBB.isEHPad() ||
           MBB.hasAddressTaken() || MBB.isInlineAsmBrIndirectTarget();
  };

  // Advance `State` across `MI`: clobber any register touched by a RegMask or
  // Def to LatticeOther, then bind `DefRegIdx` to `DefCandId` if `MI` defines
  // a tracked candidate.
  auto StepInstruction = [&](const MachineInstr &MI, LatticeState &State) {
    if (isNonCodeMetaInstr(MI))
      return;
    for (const MachineOperand &MO : MI.operands()) {
      if (MO.isRegMask()) {
        for (unsigned P = 0; P != NumTrackedGPRs; ++P)
          if (MO.clobbersPhysReg(TrackedGPR[P]))
            State[P] = LatticeOther;
        continue;
      }
      if (MO.isReg() && MO.getReg().isValid() && MO.isDef()) {
        Register Reg = MO.getReg();
        for (unsigned P = 0; P != NumTrackedGPRs; ++P)
          if (TRI.regsOverlap(Reg, TrackedGPR[P]))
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
        // Only merge registers that are live-in to `MBB`; dead registers remain
        // LatticeBot so unrelated dead values do not poison live candidates.
        uint32_t LiveMask = LiveIn[BBNum];
        for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
          if (!((LiveMask >> P) & 1u))
            continue;
          int32_t Val = LatticeBot;
          for (const MachineBasicBlock *Pred : MBB.predecessors())
            Val = meetValue(Val, OutStates[Pred->getNumber()][P]);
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

// Propagate rewritten register definitions across all CFG edges (including
// dead-register edges and mid-block exception or inlineasm_br transfers) and
// invalidate any reaching DBG_VALUE, DBG_VALUE_LIST, or DBG_PHI reading a
// rewritten register.
static void invalidateReachingDebugUses(
    MachineFunction &MF, const TargetRegisterInfo &TRI,
    const DenseMap<const MachineInstr *, unsigned> &RewrittenDefs) {
  if (RewrittenDefs.empty())
    return;

  const unsigned NumBBs = MF.getNumBlockIDs();
  SmallVector<uint32_t, 16> DirtyIn(NumBBs, 0);
  SmallVector<uint32_t, 16> DirtyOut(NumBBs, 0);
  SmallVector<uint32_t, 16> AbnormalIn(NumBBs, 0);

  auto StepDirty = [&](const MachineInstr &MI, uint32_t &CurDirty) {
    for (const MachineOperand &MO : MI.operands()) {
      if (MO.isRegMask()) {
        for (unsigned P = 0; P != NumTrackedGPRs; ++P)
          if (MO.clobbersPhysReg(TrackedGPR[P]))
            CurDirty &= ~(uint32_t(1) << P);
        continue;
      }
      if (MO.isReg() && MO.getReg().isValid() && MO.isDef()) {
        Register Reg = MO.getReg();
        for (unsigned P = 0; P != NumTrackedGPRs; ++P)
          if (TRI.regsOverlap(Reg, TrackedGPR[P]))
            CurDirty &= ~(uint32_t(1) << P);
      }
    }
    auto It = RewrittenDefs.find(&MI);
    if (It != RewrittenDefs.end())
      CurDirty |= (uint32_t(1) << It->second);
  };

  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (const MachineBasicBlock &MBB : MF) {
      unsigned BBNum = MBB.getNumber();
      uint32_t NewIn = AbnormalIn[BBNum];
      for (const MachineBasicBlock *Pred : MBB.predecessors())
        NewIn |= DirtyOut[Pred->getNumber()];

      uint32_t CurDirty = NewIn;
      for (const MachineInstr &MI : MBB) {
        if (isNonCodeMetaInstr(MI))
          continue;
        if (MI.isCall() && CurDirty != 0) {
          for (const MachineBasicBlock *Succ : MBB.successors()) {
            if (!Succ->isEHPad())
              continue;
            uint32_t &SuccAbn = AbnormalIn[Succ->getNumber()];
            if ((SuccAbn | CurDirty) != SuccAbn) {
              SuccAbn |= CurDirty;
              Changed = true;
            }
          }
        } else if (MI.getOpcode() == TargetOpcode::INLINEASM_BR &&
                   CurDirty != 0) {
          for (const MachineBasicBlock *Succ : MBB.successors()) {
            if (!Succ->isEHPad() && !Succ->isInlineAsmBrIndirectTarget())
              continue;
            uint32_t &SuccAbn = AbnormalIn[Succ->getNumber()];
            if ((SuccAbn | CurDirty) != SuccAbn) {
              SuccAbn |= CurDirty;
              Changed = true;
            }
          }
        }
        StepDirty(MI, CurDirty);
      }

      if (NewIn != DirtyIn[BBNum] || CurDirty != DirtyOut[BBNum]) {
        DirtyIn[BBNum] = NewIn;
        DirtyOut[BBNum] = CurDirty;
        Changed = true;
      }
    }
  }

  for (MachineBasicBlock &MBB : MF) {
    uint32_t CurDirty = DirtyIn[MBB.getNumber()];
    for (MachineInstr &MI : llvm::make_early_inc_range(MBB)) {
      if (MI.isDebugValue() || MI.isDebugPHI()) {
        if (CurDirty == 0)
          continue;
        if (MI.isDebugValue() && MI.getDebugExpression()->isEntryValue())
          continue;
        bool ReadsDirty = false;
        for (const MachineOperand &MO : MI.operands()) {
          if (!MO.isReg() || !MO.getReg().isValid() || !MO.isUse())
            continue;
          Register Reg = MO.getReg();
          for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
            if (((CurDirty >> P) & 1u) && TRI.regsOverlap(Reg, TrackedGPR[P])) {
              ReadsDirty = true;
              break;
            }
          }
          if (ReadsDirty)
            break;
        }
        if (ReadsDirty) {
          if (MI.isDebugValue())
            MI.setDebugValueUndef();
          else
            MI.eraseFromParent();
        }
        continue;
      }
      if (isNonCodeMetaInstr(MI))
        continue;
      StepDirty(MI, CurDirty);
    }
  }
}

static bool runRISCVDlsGotRelaxation(MachineFunction &MF) {
  if (!EnableRISCVDlsRelaxMarkers)
    return false;

  const TargetMachine &TM = MF.getTarget();
  const RISCVSubtarget &ST = MF.getSubtarget<RISCVSubtarget>();
  if (!TM.getTargetTriple().isOSBinFormatELF() ||
      TM.getRelocationModel() != Reloc::PIC_)
    return false;

  const Module *M = MF.getFunction().getParent();
  if (!M || !M->getDls())
    return false;

  const RISCVInstrInfo *TII = ST.getInstrInfo();
  const TargetRegisterInfo *TRI = ST.getRegisterInfo();
  const bool Is64Bit = ST.is64Bit();
  const unsigned ExpectedGotLoadOpc = Is64Bit ? RISCV::LD : RISCV::LW;

  // Discover candidate `AUIPC Rd_hi, %got_pcrel_hi(GV)` roots whose target
  // global may reside in Dynamically Linked Storage and whose pre-instruction
  // label is unique within MF.
  SmallVector<AuipcCandidate, 8> AuipcCands;
  DenseMap<const MachineInstr *, uint32_t> AuipcByMI;
  DenseMap<const MCSymbol *, uint32_t> AuipcByOldSym;

  for (MachineBasicBlock &MBB : MF) {
    for (MachineInstr &MI : MBB) {
      if (MI.getOpcode() != RISCV::AUIPC || MI.isBundled())
        continue;
      MCSymbol *OldHiSym = MI.getPreInstrSymbol();
      if (!OldHiSym)
        continue;
      const MachineOperand &DstMO = MI.getOperand(0);
      const MachineOperand &SymMO = MI.getOperand(1);
      if (!DstMO.isReg() || !SymMO.isGlobal() || SymMO.getOffset() != 0 ||
          SymMO.getTargetFlags() != RISCVII::MO_GOT_HI)
        continue;
      int RegIdx = getTrackedRegIdx(DstMO.getReg());
      if (RegIdx < 0 || !TM.mayUseDls(SymMO.getGlobal()))
        continue;
      if (AuipcByOldSym.contains(OldHiSym))
        continue;

      uint32_t Idx = AuipcCands.size();
      AuipcCands.push_back({&MI,
                            SymMO.getGlobal(),
                            OldHiSym,
                            static_cast<unsigned>(RegIdx),
                            true,
                            {}});
      AuipcByMI[&MI] = Idx;
      AuipcByOldSym[OldHiSym] = Idx;
    }
  }

  if (AuipcCands.empty())
    return false;

  // BasicBlockSections and MachineFunctionSplitter run after pre-emit
  // relaxation and may split individual basic blocks into separate ELF
  // sections. Restricting tracking to a single basic block keeps each AUIPC
  // marker, its GOT load(s), and every `%dls_lo` user in the same block and
  // therefore the same section.
  const bool RestrictToSingleBlock =
      MF.hasBBSections() || TM.getBBSectionsType() != BasicBlockSection::None ||
      TM.Options.FunctionSplitting == FunctionSplittingMode::All;

  // Count every non-meta MCSymbol operand in MF referencing each OldHiSym so
  // Phase 1 can verify that no stray or indirect reference was missed before
  // renaming the AUIPC pre-instruction symbol.
  DenseMap<const MCSymbol *, unsigned> TotalSymRefCount;
  for (const MachineBasicBlock &MBB : MF) {
    for (const MachineInstr &MI : MBB) {
      if (isNonCodeMetaInstr(MI))
        continue;
      for (const MachineOperand &MO : MI.operands())
        if (MO.isMCSymbol() && AuipcByOldSym.contains(MO.getMCSymbol()))
          ++TotalSymRefCount[MO.getMCSymbol()];
    }
  }

  SmallVector<uint32_t, 16> LiveIn;
  computeBackwardGPRLiveness(MF, *TRI, LiveIn);

  // Precompute registers live-in to EH pads and inlineasm_br targets for each
  // block so mid-block throwing calls and asm-goto transfers detect escapes
  // even when the register is overwritten later in the same block.
  const unsigned NumBBs = MF.getNumBlockIDs();
  SmallVector<uint32_t, 16> EHSuccLiveIn(NumBBs, 0);
  SmallVector<uint32_t, 16> AsmBrSuccLiveIn(NumBBs, 0);
  for (const MachineBasicBlock &MBB : MF) {
    unsigned BBNum = MBB.getNumber();
    for (const MachineBasicBlock *Succ : MBB.successors()) {
      uint32_t SuccMask = LiveIn[Succ->getNumber()];
      if (Succ->isEHPad())
        EHSuccLiveIn[BBNum] |= SuccMask;
      if (Succ->isEHPad() || Succ->isInlineAsmBrIndirectTarget())
        AsmBrSuccLiveIn[BBNum] |= SuccMask;
    }
  }

  // Phase 1: Track AUIPC base registers to their GOT load users (including
  // multiple GOT loads sharing one AUIPC high-part register).
  SmallVector<LatticeState, 16> AuipcIn, AuipcOut;
  computeForwardLattice(
      MF, *TRI, LiveIn, RestrictToSingleBlock,
      [&](const MachineInstr &MI, int32_t &CandId, unsigned &RegIdx) {
        auto It = AuipcByMI.find(&MI);
        if (It == AuipcByMI.end())
          return false;
        CandId = static_cast<int32_t>(It->second);
        RegIdx = AuipcCands[It->second].RegIdx;
        return true;
      },
      AuipcIn, AuipcOut);

  // If an AUIPC high-part register reaches a live-in CFG merge whose joined
  // state is LatticeOther, another path supplies a different value in the same
  // register, so the AUIPC cannot safely be redirected or folded.
  for (const MachineBasicBlock &MBB : MF) {
    unsigned BBNum = MBB.getNumber();
    uint32_t LiveMask = LiveIn[BBNum];
    for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
      if (!((LiveMask >> P) & 1u) || AuipcIn[BBNum][P] != LatticeOther)
        continue;
      for (const MachineBasicBlock *Pred : MBB.predecessors()) {
        int32_t PredVal = AuipcOut[Pred->getNumber()][P];
        if (PredVal >= 0)
          AuipcCands[PredVal].Eligible = false;
      }
    }
  }

  SmallVector<GotLoadNode, 8> Loads;
  DenseMap<const MachineInstr *, uint32_t> LoadByMI;

  // Walk each block to match every reaching use of an AUIPC high-part register
  // to a pointer-sized GOT load (`LD` on RV64, `LW` on RV32) carrying
  // `%pcrel_lo(OldHiSym)`. Any other use disqualifies that AUIPC candidate.
  for (MachineBasicBlock &MBB : MF) {
    unsigned BBNum = MBB.getNumber();
    uint32_t EHMask = EHSuccLiveIn[BBNum];
    uint32_t AsmBrMask = AsmBrSuccLiveIn[BBNum];
    LatticeState State = AuipcIn[BBNum];
    for (MachineInstr &MI : MBB) {
      if (isNonCodeMetaInstr(MI))
        continue;

      uint32_t AbnormalLiveMask = 0;
      if (MI.isCall())
        AbnormalLiveMask = EHMask;
      else if (MI.getOpcode() == TargetOpcode::INLINEASM_BR)
        AbnormalLiveMask = AsmBrMask;
      if (AbnormalLiveMask != 0) {
        for (unsigned P = 0; P != NumTrackedGPRs; ++P)
          if (((AbnormalLiveMask >> P) & 1u) && State[P] >= 0)
            AuipcCands[State[P]].Eligible = false;
      }

      for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
        int32_t AuipcId = State[P];
        if (AuipcId < 0)
          continue;

        unsigned UseCount = 0;
        for (const MachineOperand &MO : MI.operands()) {
          if (MO.isReg() && MO.getReg().isValid() && MO.isUse() &&
              !MO.isUndef() && TRI->regsOverlap(MO.getReg(), TrackedGPR[P]))
            ++UseCount;
        }
        if (UseCount == 0)
          continue;

        AuipcCandidate &AC = AuipcCands[AuipcId];
        bool ValidGotLoad = false;
        // Require a single use operand (base register), unbundled instruction,
        // no pre-existing pre-instruction symbol, pointer-sized GOT load
        // opcode, non-x0 destination, and `%pcrel_lo(AC.OldHiSym) + 0`.
        if (UseCount == 1 && !MI.isBundled() &&
            MI.getPreInstrSymbol() == nullptr &&
            MI.getOpcode() == ExpectedGotLoadOpc && MI.getNumOperands() >= 3) {
          const MachineOperand &DstMO = MI.getOperand(0);
          const MachineOperand &BaseMO = MI.getOperand(1);
          const MachineOperand &LoMO = MI.getOperand(2);
          int DstIdx = DstMO.isReg() ? getTrackedRegIdx(DstMO.getReg()) : -1;
          if (DstIdx >= 0 && BaseMO.isReg() &&
              BaseMO.getReg() == TrackedGPR[P] && LoMO.isMCSymbol() &&
              LoMO.getMCSymbol() == AC.OldHiSym && LoMO.getOffset() == 0 &&
              LoMO.getTargetFlags() == RISCVII::MO_PCREL_LO &&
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

      // Advance `State` across clobbers/defs *after* inspecting uses so a
      // self-overwriting GOT load (`ld a0, %pcrel_lo(L)(a0)`) matches `a0` as
      // the AUIPC base and then immediately kills the AUIPC state in `a0`.
      for (const MachineOperand &MO : MI.operands()) {
        if (MO.isRegMask()) {
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (MO.clobbersPhysReg(TrackedGPR[P]))
              State[P] = LatticeOther;
          continue;
        }
        if (MO.isReg() && MO.getReg().isValid() && MO.isDef()) {
          Register Reg = MO.getReg();
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (TRI->regsOverlap(Reg, TrackedGPR[P]))
              State[P] = LatticeOther;
        }
      }
      auto It = AuipcByMI.find(&MI);
      if (It != AuipcByMI.end())
        State[AuipcCands[It->second].RegIdx] = static_cast<int32_t>(It->second);
    }
  }

  // Filter to AUIPC candidates where every reference to OldHiSym in MF was
  // accounted for by a matched GOT load.
  DenseMap<uint32_t, uint32_t> ActiveLoadToAuipc;
  for (uint32_t I = 0, E = AuipcCands.size(); I != E; ++I) {
    AuipcCandidate &AC = AuipcCands[I];
    if (!AC.Eligible || AC.LoadIndices.empty() ||
        AC.LoadIndices.size() != TotalSymRefCount.lookup(AC.OldHiSym)) {
      AC.Eligible = false;
      continue;
    }
    for (uint32_t LoadIdx : AC.LoadIndices)
      ActiveLoadToAuipc[LoadIdx] = I;
  }

  if (ActiveLoadToAuipc.empty())
    return false;

  // Phase 2: Track GOT load result registers to dependent 12-bit offset users
  // and detect any escaping or unsupported uses.
  SmallVector<LatticeState, 16> LoadIn, LoadOut;
  computeForwardLattice(
      MF, *TRI, LiveIn, RestrictToSingleBlock,
      [&](const MachineInstr &MI, int32_t &CandId, unsigned &RegIdx) {
        auto It = LoadByMI.find(&MI);
        if (It == LoadByMI.end() || !ActiveLoadToAuipc.contains(It->second))
          return false;
        CandId = static_cast<int32_t>(It->second);
        RegIdx = Loads[It->second].RegIdx;
        return true;
      },
      LoadIn, LoadOut);

  // If a loaded pointer reaches a live-in CFG merge with a conflicting value
  // (LatticeOther), downstream instructions cannot safely absorb a biased
  // anchor offset for only one predecessor; mark the load as escaped so Phase
  // 3 materializes the true address with a self-`ADDI`.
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

  // Classify every reaching use of each active GOT load's destination register.
  for (MachineBasicBlock &MBB : MF) {
    unsigned BBNum = MBB.getNumber();
    uint32_t EHMask = EHSuccLiveIn[BBNum];
    uint32_t AsmBrMask = AsmBrSuccLiveIn[BBNum];
    LatticeState State = LoadIn[BBNum];
    for (MachineInstr &MI : MBB) {
      if (isNonCodeMetaInstr(MI))
        continue;

      uint32_t AbnormalLiveMask = 0;
      if (MI.isCall())
        AbnormalLiveMask = EHMask;
      else if (MI.getOpcode() == TargetOpcode::INLINEASM_BR)
        AbnormalLiveMask = AsmBrMask;
      if (AbnormalLiveMask != 0) {
        for (unsigned P = 0; P != NumTrackedGPRs; ++P)
          if (((AbnormalLiveMask >> P) & 1u) && State[P] >= 0)
            Loads[State[P]].HasEscape = true;
      }

      for (unsigned P = 0; P != NumTrackedGPRs; ++P) {
        int32_t LoadId = State[P];
        if (LoadId < 0)
          continue;

        unsigned UseCount = 0;
        for (const MachineOperand &MO : MI.operands()) {
          if (MO.isReg() && MO.getReg().isValid() && MO.isUse() &&
              !MO.isUndef() && TRI->regsOverlap(MO.getReg(), TrackedGPR[P]))
            ++UseCount;
        }
        if (UseCount == 0)
          continue;

        // Require `UseCount == 1` so instructions that also consume the
        // pointer as a value (such as `sd a0, 0(a0)`) are treated as escapes;
        // folding a biased anchor offset into the address would still store
        // the biased pointer. By contrast, a self-overwriting load (`ld a0,
        // 0(a0)`) has only one use operand (operand 1) and one def operand
        // (operand 0), so it folds cleanly and the def loop below kills `a0`.
        GotLoadNode &LN = Loads[LoadId];
        if (UseCount == 1 && isFoldableLo12Use(MI, TrackedGPR[P], Is64Bit))
          LN.Users.push_back({&MI});
        else
          LN.HasEscape = true;
      }

      // Advance `State` across clobbers/defs after checking uses so
      // self-overwriting loads (`ld a0, 0(a0)`) end the pointer's lifetime
      // immediately after being recorded as foldable users.
      for (const MachineOperand &MO : MI.operands()) {
        if (MO.isRegMask()) {
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (MO.clobbersPhysReg(TrackedGPR[P]))
              State[P] = LatticeOther;
          continue;
        }
        if (MO.isReg() && MO.getReg().isValid() && MO.isDef()) {
          Register Reg = MO.getReg();
          for (unsigned P = 0; P != NumTrackedGPRs; ++P)
            if (TRI->regsOverlap(Reg, TrackedGPR[P]))
              State[P] = LatticeOther;
        }
      }
      auto It = LoadByMI.find(&MI);
      if (It != LoadByMI.end() && ActiveLoadToAuipc.contains(It->second))
        State[Loads[It->second].RegIdx] = static_cast<int32_t>(It->second);
    }
  }

  // Phase 3: Attach `.Ldls_got_hi*` and `.Ldls_got_load*` pre-instruction
  // markers and rewrite dependent instructions (or materialize self-`ADDI`s).
  MCContext &Ctx = MF.getContext();
  DenseMap<const MachineInstr *, unsigned> RewrittenDefs;
  bool AnyChanged = false;

  for (AuipcCandidate &AC : AuipcCands) {
    if (!AC.Eligible)
      continue;

    // Skip groups where every paired GOT load is completely dead (neither
    // escaping nor feeding any foldable user).
    bool AnyLiveLoad = false;
    for (uint32_t LoadIdx : AC.LoadIndices)
      if (Loads[LoadIdx].HasEscape || !Loads[LoadIdx].Users.empty())
        AnyLiveLoad = true;
    if (!AnyLiveLoad)
      continue;

    // Replace the AUIPC's pre-instruction label with a `.Ldls_got_hi*` marker,
    // drop any instruction-ref debug number, and record `Rd_hi` as rewritten
    // because the linker may fold the AUIPC to `nop` or redirect it to a
    // biased anchor slot.
    MCSymbol *HiSym = Ctx.createNamedTempSymbol("dls_got_hi");
    AC.AuipcMI->setPreInstrSymbol(MF, HiSym);
    AC.AuipcMI->dropDebugNumber();
    RewrittenDefs[AC.AuipcMI] = AC.RegIdx;

    for (uint32_t LoadIdx : AC.LoadIndices) {
      GotLoadNode &LN = Loads[LoadIdx];
      LN.LoadMI->getOperand(2).ChangeToMCSymbol(HiSym, RISCVII::MO_PCREL_LO);
      LN.LoadMI->getOperand(2).setOffset(0);

      MCSymbol *LoadSym = Ctx.createNamedTempSymbol("dls_got_load");
      LN.LoadMI->setPreInstrSymbol(MF, LoadSym);

      if (!LN.HasEscape && !LN.Users.empty()) {
        // Every user is a foldable 32-bit I/S-type offset instruction. Drop
        // any instruction-ref debug number on the load, record `PtrReg` as
        // rewritten (at runtime it may hold a biased anchor or PC-relative
        // `auipc` high part), and replace each user's immediate with
        // `%dls_lo(LoadSym + ByteOff)`.
        LN.LoadMI->dropDebugNumber();
        RewrittenDefs[LN.LoadMI] = LN.RegIdx;
        for (const FoldableLo12Use &Use : LN.Users) {
          MachineOperand &ImmMO = Use.MI->getOperand(2);
          int64_t ByteOff = ImmMO.getImm();
          ImmMO.ChangeToMCSymbol(LoadSym, RISCVII::MO_DLS_LO);
          ImmMO.setOffset(ByteOff);
        }
      } else {
        // The pointer either escapes to an unsupported use/merge or this load
        // is a dead sibling sharing `HiSym` with another live load (every load
        // referencing `HiSym` must carry at least one `%dls_lo` dependent so
        // LLD does not see an unmarked `R_RISCV_PCREL_LO12_I` and disqualify
        // the entire group). Emit `ADDI PtrReg, PtrReg, %dls_lo(LoadSym)`
        // immediately after the load so `PtrReg` holds the exact address for
        // all downstream users, transferring any `debug-instr-number` to the
        // new `ADDI`. Preserve any `Dead` flag on the new `ADDI`'s def while
        // clearing it on the load.
        MCPhysReg PtrReg = TrackedGPR[LN.RegIdx];
        bool WasDead = LN.LoadMI->getOperand(0).isDead();
        LN.LoadMI->getOperand(0).setIsDead(false);
        RegState DefFlags = RegState::Define;
        if (WasDead)
          DefFlags |= RegState::Dead;
        MachineInstr *AddiMI =
            BuildMI(*LN.LoadMI->getParent(),
                    std::next(LN.LoadMI->getIterator()),
                    LN.LoadMI->getDebugLoc(), TII->get(RISCV::ADDI))
                .addReg(PtrReg, DefFlags)
                .addReg(PtrReg, RegState::Kill)
                .addSym(LoadSym, RISCVII::MO_DLS_LO)
                .getInstr();
        if (unsigned DbgNum = LN.LoadMI->peekDebugInstrNum()) {
          LN.LoadMI->dropDebugNumber();
          AddiMI->setDebugInstrNum(DbgNum);
        }
      }
    }
    AnyChanged = true;
  }

  invalidateReachingDebugUses(MF, *TRI, RewrittenDefs);
  return AnyChanged;
}

bool RISCVDlsGotRelaxationLegacy::runOnMachineFunction(MachineFunction &MF) {
  return runRISCVDlsGotRelaxation(MF);
}

PreservedAnalyses
RISCVDlsGotRelaxationPass::run(MachineFunction &MF,
                               MachineFunctionAnalysisManager &) {
  return runRISCVDlsGotRelaxation(MF)
             ? getMachineFunctionPassPreservedAnalyses()
                   .preserveSet<CFGAnalyses>()
             : PreservedAnalyses::all();
}
