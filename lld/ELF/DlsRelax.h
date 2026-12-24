//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Declares the generic ELF Dynamically Linked Storage (DLS) GOT-slot anchor
/// sharing and non-DLS PC-relative folding interfaces and target hooks.
///
//===----------------------------------------------------------------------===//

#ifndef LLD_ELF_DLSRELAX_H
#define LLD_ELF_DLSRELAX_H

#include "Relocations.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include <cstddef>
#include <cstdint>

namespace lld::elf {
struct Ctx;
class InputSection;
class Symbol;

// Generic Dynamically Linked Storage (DLS) GOT-relaxation framework.
//
// Marker-group data model:
// Compilers emit GOT-indirect sequences annotated with target-specific
// R_DLS_RELAX marker relocations that link three tiers into a DlsGroupTree:
//   1. Root GOT relocation referencing the target symbol's GOT slot. A root
//      may be a two-instruction sequence (e.g., AArch64 `ADRP`+`LDR` with
//      R_AARCH64_ADR_GOT_PAGE, RISC-V `AUIPC`+`LD` with R_RISCV_GOT_HI20) or a
//      single-instruction GOT load (e.g., x86-64 `movq @GOTPCREL` with
//      R_X86_64_REX_GOTPCRELX, AArch64 literal `LDR :got:` with
//      R_AARCH64_GOT_LD_PREL19).
//   2. One or more GOT load nodes (DlsLoadNode) that load the pointer from
//      that GOT slot into a register (`rPtr`). For single-instruction GOT
//      loads, the sole load node coincides with the root relocation; for
//      split-addressing sequences on AArch64 and RISC-V, multiple lo12 loads
//      may share one page/hi20 root.
//   3. Dependent offset-bearing instructions (DlsDepUse) consuming `rPtr` with
//      an immediate displacement or offset, allowing either an intra-PT_DLS
//      anchor delta or a direct PC-relative offset to be folded into them.
//
// Pipeline lifecycle across LLD's Writer passes:
//   1. prepareDlsGotRelaxation (called from Writer::finalizeSections after
//      scanRelocations and before copyLocalSymbols / postScanRelocations):
//      discovers and validates marker groups via target hooks, records local
//      `.L` marker symbols consumed solely by DLS relaxation relocations for
//      `.symtab` elision, determines per-group eligibility, clears premature
//      NEEDS_GOT flags on candidate symbols without unsuppressed GOT
//      references, and marks `.got` as resizable if any non-DLS group may
//      later fall back.
//   2. finalizeDlsGotAndSentinel (called from Writer::finalizeSections, before
//      removeUnusedSyntheticSections): predicts static intra-PT_DLS offsets,
//      synthesizes shared hidden GOT[anchor_k] slots for eligible DLS groups,
//      tentatively suppresses GOT relocations for eligible non-DLS groups, and
//      finalizes `.relr.dls.dyn` with fail-fast R_*_DLS_RELATIVE sentinel
//      peeling.
//   3. relaxDlsNonDlsGroups (called inside
//      Writer::finalizeAddressDependentContent): verifies PC-relative reach
//      once real section and symbol VAs are assigned, reverting out-of-range
//      NonDlsZeroGot groups to UnrelaxedGot with on-demand GOT allocation.
//   4. applyDlsRelaxations (called at the end of target relocateAlloc):
//      dispatches to target hooks to patch instructions and dependent offsets,
//      cross-checking predicted vs. final PT_DLS deltas for DlsAnchor groups.

/// Relaxation strategy selected for a validated DLS marker group.
enum class DlsGroupMode : uint8_t {
  /// Retain a dedicated GOT[target] entry with zero anchor delta.
  UnrelaxedGot,
  /// Share a synthesized GOT[anchor_k] entry pointing into PT_DLS (biased by
  /// `anchorBias`), folding `delta = off(target) - off(anchor_k)` into every
  /// dependent instruction.
  DlsAnchor,
  /// Eliminate the GOT entry and GOT load, folding the group into direct
  /// PC-relative addressing (or zero-GOT PC-relative address materialization).
  NonDlsZeroGot,
};

/// A single dependent offset-bearing instruction marked with R_DLS_RELAX that
/// consumes the pointer loaded by its parent DlsLoadNode.
struct DlsDepUse {
  /// Index of this dependent relocation in `tree.sec->relocs()`.
  size_t relocIdx = 0;
  /// Original target-specific ELF relocation type (for example,
  /// R_X86_64_DLS_DISP32, R_AARCH64_DLS_ADD12, R_AARCH64_DLS_LDST12, or
  /// R_RISCV_DLS_LO12_{I,S}).
  RelType type = 0;
  /// Signed byte addend from the dependent relocation, combined with
  /// `DlsGroupTree::delta` when using a shared PT_DLS anchor.
  int64_t addend = 0;
  /// Target-specific per-use metadata (for example, the log2 access scale
  /// shift decoded from an AArch64 load/store instruction for
  /// R_AARCH64_DLS_LDST12).
  uint8_t targetInfo = 0;
};

/// A GOT load instruction attached to a DlsGroupTree root that materializes a
/// pointer in `rPtr` for one or more dependent instructions.
struct DlsLoadNode {
  /// Section offset of the marker label identifying the start of this GOT load
  /// instruction (including any leading prefixes on x86-64).
  uint64_t labelOff = 0;
  /// Index in `tree.sec->relocs()` of the relocation on the GOT load
  /// instruction (equals `rootRelocIdx` on x86-64, or points to the lo12 load
  /// relocation on AArch64 and RISC-V).
  size_t loadRelocIdx = 0;
  /// Original RelExpr of `loadRelocIdx` saved before tentative suppression,
  /// restored if a NonDlsZeroGot group falls back to UnrelaxedGot when
  /// `DlsRelaxHooks::suppressLoadRelocsForNonDls` is true.
  RelExpr origLoadExpr = R_NONE;
  /// Byte length of the GOT load instruction (used on variable-length ISAs
  /// such as x86-64 to rewrite or NOP-pad the load and compute instruction
  /// boundaries).
  uint8_t loadInsnLen = 0;
  /// Destination architectural register number receiving the loaded pointer;
  /// validated against the base register of every use in `deps`.
  uint8_t rPtr = 0;
  /// Dependent offset-bearing instructions consuming `rPtr` from this load.
  llvm::SmallVector<DlsDepUse, 4> deps;
};

/// A marker group rooted at one GOT relocation, together with its GOT load
/// node(s), dependent uses, eligibility state, and final relaxation decision.
struct DlsGroupTree {
  /// Input section containing the root relocation, load nodes, and dependent
  /// uses.
  InputSection *sec = nullptr;
  /// 1-based canonical input section order index assigned during discovery,
  /// used as a deterministic tie-breaker when sorting anchor candidates.
  size_t secOrderIdx = 0;
  /// Index in `sec->relocs()` of the root GOT relocation (for example,
  /// R_X86_64_REX_GOTPCRELX, R_AARCH64_ADR_GOT_PAGE, or R_RISCV_GOT_HI20).
  size_t rootRelocIdx = 0;
  /// Original RelExpr of `rootRelocIdx`, used to restore a non-relaxing GOT
  /// expression if a tentative NonDlsZeroGot group reverts to UnrelaxedGot.
  RelExpr origRootExpr = R_NONE;
  /// Original target symbol referenced by the root GOT relocation.
  Symbol *target = nullptr;
  /// Effective logical addend on the root GOT relocation (must be zero for
  /// relaxation eligibility; on x86-64 this compensates for the implicit -4
  /// RIP-relative displacement bias).
  int64_t gotAddend = 0;
  /// Destination register of the root GOT-page/hi20 instruction on
  /// split-addressing targets (AArch64 ADRP / RISC-V AUIPC); unused on x86-64.
  uint8_t rootReg = 0;
  /// False if marker validation failed while constructing this group; invalid
  /// groups are skipped during patching.
  bool valid = true;
  /// True if the group satisfies target-independent and target-specific
  /// eligibility rules for anchor sharing or non-DLS PC-relative folding.
  bool eligible = true;
  /// Relaxation mode selected for this group (tentative for NonDlsZeroGot
  /// until confirmed by relaxDlsNonDlsGroups).
  DlsGroupMode mode = DlsGroupMode::UnrelaxedGot;
  /// Non-negative byte offset `off(target) - off(anchor_k)` added to each
  /// dependent use's addend when `mode == DlsGroupMode::DlsAnchor`; 0
  /// otherwise.
  int64_t delta = 0;
  /// Symbol whose GOT slot is targeted by the root relocation (`target` for
  /// UnrelaxedGot, or the synthesized hidden anchor symbol for DlsAnchor).
  Symbol *gotSym = nullptr;
  /// One or more GOT load nodes driven by this root relocation.
  llvm::SmallVector<DlsLoadNode, 1> loads;
};

/// Per-link state storing all discovered DLS relaxation groups, their
/// per-section lookup index, and local `.L` marker symbols eligible for
/// `.symtab` elision.
struct DlsRelaxState {
  /// All discovered marker groups across live allocatable input sections.
  llvm::SmallVector<DlsGroupTree, 0> trees;
  /// Maps each InputSection to the indices of its groups in `trees`.
  llvm::DenseMap<const InputSection *, llvm::SmallVector<uint32_t, 4>> secTrees;
  /// Local STT_NOTYPE `.L` marker symbols referenced solely by consumed DLS
  /// relaxation relocations (plus any target-specific paired marker
  /// relocations such as RISC-V R_RISCV_PCREL_LO12_I on a recognized DLS GOT
  /// load). Dropped from `.symtab` in final links unless `-r`,
  /// `--emit-relocs`, or `--discard-none` is active.
  llvm::DenseSet<const Symbol *> elidedMarkerSyms;
};

/// Target-specific hooks implementing architecture-dependent DLS
/// GOT-relaxation group discovery, delta/range checking, and instruction
/// patching.
struct DlsRelaxHooks {
  /// Maximum non-negative byte span `off(target) - off(anchor_k)` that one
  /// shared GOT[anchor_k] entry may cover before a new anchor is allocated
  /// (for example, INT32_MAX on x86-64, 4095 * 16 on AArch64, 4095 on RISC-V).
  uint64_t anchorMaxSpan = 0;
  /// Constant byte bias added to each synthesized anchor symbol's value inside
  /// PT_DLS so targets with signed immediate offsets can cover the full
  /// positive span from the anchor's base offset (for example, +2048 / 0x800
  /// on RISC-V so signed 12-bit immediates [-2048, +2047] cover [0, 4095]; 0
  /// on x86-64 and AArch64).
  uint64_t anchorBias = 0;
  /// Whether the generic driver should suppress `load.loadRelocIdx` to R_NONE
  /// when tentatively selecting NonDlsZeroGot and restore `load.origLoadExpr`
  /// on fallback (true on RISC-V where the load carries R_RISCV_PCREL_LO12_I;
  /// false on x86-64 where root and load share one relocation and on AArch64
  /// where R_AARCH64_DLS_GOT_LO12 is already cleared during discovery).
  bool suppressLoadRelocsForNonDls = false;

  virtual ~DlsRelaxHooks() = default;

  /// Discover and validate all DLS marker groups in \p sec, clearing handled
  /// R_DLS_RELAX expressions to R_NONE and appending trees (tagged with
  /// \p secIdx) to \p state.
  virtual void buildSectionGroups(Ctx &ctx, InputSection &sec, size_t secIdx,
                                  DlsRelaxState &state) const = 0;
  /// Report any target-specific paired marker relocations belonging to a
  /// recognized DLS group \p tree that are not themselves tagged with
  /// R_DLS_RELAX (for example, RISC-V R_RISCV_PCREL_LO12_I on a DLS GOT load
  /// referencing the AUIPC `.L` marker).
  virtual void collectExtraMarkerRelocs(
      const DlsGroupTree &tree,
      llvm::function_ref<void(const InputSection *, size_t)> addSite) const {}
  /// Return whether a non-DLS candidate \p tree has dependent addends and
  /// structure compatible with zero-GOT PC-relative folding before final
  /// addresses are assigned.
  virtual bool canStaticallyFoldNonDls(const DlsGroupTree &tree) const = 0;
  /// Return whether a single dependent use \p dep can encode the combined
  /// offset `dep.addend + delta` (accounting for `anchorBias`, alignment,
  /// scaling, and immediate width) without overflow.
  virtual bool canDepUseDlsDelta(const DlsDepUse &dep, int64_t delta) const = 0;
  /// Return whether a tentative NonDlsZeroGot \p tree can be folded into
  /// direct PC-relative addressing at section address \p secAddr targeting
  /// \p targetVA within architecture range and errata constraints.
  virtual bool canFoldNonDlsGroup(Ctx &ctx, const DlsGroupTree &tree,
                                  uint64_t secAddr,
                                  uint64_t targetVA) const = 0;
  /// Patch dependent instructions (and any target-specific load relocations)
  /// in \p buf for an UnrelaxedGot (`delta == 0`) or DlsAnchor (`delta >= 0`)
  /// group.
  virtual void applyGotOrAnchorGroup(Ctx &ctx, const DlsGroupTree &tree,
                                     uint8_t *buf) const = 0;
  /// Rewrite the root, load node(s), and dependent instructions in \p buf into
  /// direct PC-relative addressing for a confirmed NonDlsZeroGot group at
  /// final section address \p secAddr.
  virtual void applyNonDlsZeroGotGroup(Ctx &ctx, const DlsGroupTree &tree,
                                       uint64_t secAddr,
                                       uint8_t *buf) const = 0;
};

/// Return true if \p delta is non-negative and every dependent use in every
/// load node of \p tree accepts \p delta via \p hooks.
bool canTreeUseDlsDelta(const DlsRelaxHooks &hooks, const DlsGroupTree &tree,
                        int64_t delta);

/// Stage 1: Discover DLS relaxation groups, validate marker linkage, record
/// consumed `.L` marker symbols for `.symtab` elision, and suppress premature
/// NEEDS_GOT flags on relaxable candidate symbols before copyLocalSymbols and
/// postScanRelocations.
void prepareDlsGotRelaxation(Ctx &ctx);

/// Stage 2: Predict intra-PT_DLS offsets, synthesize shared GOT[anchor_k]
/// entries for eligible DLS groups, tentatively suppress GOT relocations for
/// non-DLS groups, finalize `.relr.dls.dyn`, and peel the fail-fast
/// R_*_DLS_RELATIVE sentinel before unused synthetic sections are removed.
void finalizeDlsGotAndSentinel(Ctx &ctx);

/// Stage 3: Verify PC-relative ranges for tentative NonDlsZeroGot groups
/// during iterative address relaxation, reverting out-of-range groups to
/// UnrelaxedGot with on-demand GOT allocation. Returns true if any new GOT
/// slot was allocated.
bool relaxDlsNonDlsGroups(Ctx &ctx);

/// Stage 4: Patch instructions and dependent offset relocations belonging to
/// validated DLS and non-DLS relaxation groups in \p sec after standard
/// relocations have been applied to \p buf.
void applyDlsRelaxations(Ctx &ctx, InputSection &sec, uint8_t *buf);
} // namespace lld::elf

#endif
