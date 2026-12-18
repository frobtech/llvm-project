//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implements target-independent ELF Dynamically Linked Storage (DLS) GOT-slot
/// anchor sharing, sentinel peeling, and non-DLS PC-relative relaxation.
///
//===----------------------------------------------------------------------===//
//
// Implements the target-independent linker relaxation framework for
// Dynamically Linked Storage (DLS):
//
// 1. Under -z dls (for non-preemptible SHF_DLS symbols):
//    Synthesizes module-wide GOT[anchor_k] slots at intra-PT_DLS boundaries so
//    multiple SHF_DLS globals across translation units share a single GOT word
//    and DT_DLS_RELR dynamic relocation, folding each variable's intra-arena
//    delta (off(target) - off(anchor_k)) into the dependent instructions.
//
// 2. Under -z nodls or for non-SHF_DLS local definitions:
//    Eliminates the GOT load and GOT slot completely by folding dependent
//    instructions into direct PC-relative addressing (or zero-GOT PC-relative
//    address materialization when multi-use offsets cross a page/hi20 boundary
//    or use non-PC-relative-foldable addressing modes).
//
//===----------------------------------------------------------------------===//

#include "DlsRelax.h"
#include "Config.h"
#include "InputFiles.h"
#include "InputSection.h"
#include "LinkerScript.h"
#include "OutputSections.h"
#include "Relocations.h"
#include "Symbols.h"
#include "SyntheticSections.h"
#include "Target.h"
#include "Writer.h"
#include "lld/Common/Memory.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/Support/MathExtras.h"
#include <tuple>

using namespace llvm;
using namespace llvm::ELF;
using namespace lld;
using namespace lld::elf;

// Anchors are always placed at or before the variables they serve, so intra-DLS
// deltas are strictly non-negative. Every dependent use across every load node
// driven by the shared root GOT slot must be able to encode `dep.addend +
// delta` (taking any target anchor bias and access scaling into account).
bool elf::canTreeUseDlsDelta(const DlsRelaxHooks &hooks,
                             const DlsGroupTree &tree, int64_t delta) {
  if (delta < 0)
    return false;
  for (const DlsLoadNode &load : tree.loads)
    for (const DlsDepUse &dep : load.deps)
      if (!hooks.canDepUseDlsDelta(dep, delta))
        return false;
  return true;
}

// Stage 1 (called from Writer::finalizeSections after scanRelocations and
// before copyLocalSymbols / postScanRelocations): discover DLS marker groups,
// record consumed `.L` marker symbols for `.symtab` elision, check per-group
// eligibility, and suppress premature NEEDS_GOT flags on candidate symbols
// that have no unsuppressed GOT references remaining in the link.
void elf::prepareDlsGotRelaxation(Ctx &ctx) {
  // Fast path: relocatable links have no final GOT/PT_DLS layout, and targets
  // without DLS hooks or links without live R_DLS_RELAX markers avoid
  // allocating DlsRelaxState altogether.
  if (ctx.arg.relocatable)
    return;
  const DlsRelaxHooks *hooks = ctx.target->getDlsRelaxHooks();
  if (!hooks)
    return;

  bool anyDlsRelaxReloc = false;
  for (InputSection *isec : ctx.inputSections) {
    if (!isec->isLive() || !(isec->flags & SHF_ALLOC))
      continue;
    if (llvm::any_of(isec->relocs(), [](const Relocation &r) {
          return r.expr == R_DLS_RELAX;
        })) {
      anyDlsRelaxReloc = true;
      break;
    }
  }
  if (!anyDlsRelaxReloc)
    return;

  auto *state = make<DlsRelaxState>();
  ctx.dlsRelax = state;

  // Record every consumed DLS marker relocation site `(sec, offset, type)` and
  // collect its local STT_NOTYPE `.L` target symbols before buildSectionGroups
  // clears R_DLS_RELAX expressions to R_NONE.
  DenseSet<std::tuple<const InputSection *, uint64_t, uint32_t>>
      markerRelocSites;
  DenseSet<const Symbol *> candidateMarkers;
  DenseSet<const ObjFile *> markerFiles;
  auto recordMarkerReloc = [&](const InputSection *sec, const Relocation &r) {
    markerRelocSites.insert({sec, r.offset, uint32_t(r.type)});
    auto *d = dyn_cast_or_null<Defined>(r.sym);
    if (!d || !d->isLocal() || d->type != STT_NOTYPE ||
        !d->getName().starts_with(".L"))
      return;
    candidateMarkers.insert(d);
    if (auto *f = dyn_cast_or_null<ObjFile>(d->file))
      markerFiles.insert(f);
  };

  // Discover and validate marker groups per live allocatable section, tracking
  // a 1-based canonical section order index for deterministic anchor sorting.
  size_t secIdx = 0;
  for (InputSection *isec : ctx.inputSections) {
    ++secIdx;
    if (!isec->isLive() || !(isec->flags & SHF_ALLOC))
      continue;
    bool secHasDls = false;
    for (const Relocation &r : isec->relocs()) {
      if (r.expr != R_DLS_RELAX)
        continue;
      secHasDls = true;
      recordMarkerReloc(isec, r);
    }
    if (!secHasDls)
      continue;
    hooks->buildSectionGroups(ctx, *isec, secIdx, *state);
  }

  // Also include target-specific paired marker relocations (such as RISC-V
  // R_RISCV_PCREL_LO12_I on a recognized DLS GOT load). This runs before any
  // early return or `-z nodls-relax` / `--no-relax` check because final links
  // still consume all DLS relaxation relocations.
  for (const DlsGroupTree &tree : state->trees)
    hooks->collectExtraMarkerRelocs(
        tree, [&](const InputSection *sec, size_t relIdx) {
          recordMarkerReloc(sec, sec->relocs()[relIdx]);
        });

  // Preserve any candidate `.L` marker that is also referenced by an unrelated
  // relocation in any live section of its defining object file. Local symbols
  // can only be referenced within their defining file, so scanning only
  // `markerFiles` is exact.
  if (!candidateMarkers.empty()) {
    SmallVector<Elf_Rela, 0> relStorage;
    for (const ObjFile *f : markerFiles) {
      for (InputSection *isec : f->getSections()) {
        if (!isec || !isec->isLive() || isec->relSecIdx == 0)
          continue;
        for (const Elf_Rela &rel : isec->relas(relStorage)) {
          const Symbol &sym = f->getRelocTargetSym(rel);
          if (!candidateMarkers.contains(&sym))
            continue;
          uint32_t type = rel.getType(ctx.arg.isMips64EL);
          if (!markerRelocSites.contains({isec, rel.r_offset, type}))
            candidateMarkers.erase(&sym);
        }
      }
    }
    state->elidedMarkerSyms = std::move(candidateMarkers);
  }

  if (state->trees.empty())
    return;

  DenseSet<std::pair<const InputSection *, size_t>> suppressedGotRoots;
  DenseSet<Symbol *> candidateSyms;
  bool hasEligibleNonDls = false;

  // Filter discovered groups against target-independent and target-specific
  // eligibility rules. Groups remain unrelaxed (retaining GOT[target]) when:
  // - Relaxation is disabled (--no-relax or -z nodls-relax), or marker
  //   validation failed.
  // - The target is preemptible or undefined (must interpose through its own
  //   GOT slot), a GNU IFUNC (needs resolver indirection), MTE-tagged (carries
  //   per-symbol tag bits in its pointer), PAuth-signed (uses a per-symbol
  //   pointer signature in its GOT slot), TLS (uses thread-pointer addressing),
  //   or absolute (not a section/PT_DLS address).
  // - The root GOT relocation carries a non-zero logical addend.
  // - Any load node has zero marked dependent uses (unmarked instructions might
  //   consume the exact GOT[target] pointer).
  // - A non-DLS group's dependent addends cannot be folded statically.
  for (DlsGroupTree &tree : state->trees) {
    Symbol *sym = tree.target;
    if (!ctx.arg.relax || !ctx.arg.zDlsRelax || !tree.valid || !sym ||
        sym->isPreemptible || !sym->isDefined() || sym->isGnuIFunc() ||
        sym->isTagged() || sym->hasFlag(NEEDS_GOT_AUTH) || sym->isTls() ||
        isAbsolute(*sym) || tree.gotAddend != 0) {
      tree.eligible = false;
      continue;
    }
    for (const DlsLoadNode &load : tree.loads)
      if (load.deps.empty())
        tree.eligible = false;
    if (!isDlsSymbol(*sym) && !hooks->canStaticallyFoldNonDls(tree))
      tree.eligible = false;
    if (!tree.eligible)
      continue;

    suppressedGotRoots.insert({tree.sec, tree.rootRelocIdx});
    candidateSyms.insert(sym);
    if (!isDlsSymbol(*sym))
      hasEligibleNonDls = true;
  }

  if (candidateSyms.empty())
    return;

  // Clear NEEDS_GOT on candidate symbols so postScanRelocations does not
  // allocate dedicated GOT[target] slots for symbols that will be served by
  // shared GOT[anchor_k] entries or folded into PC-relative accesses. Then
  // rescan all live allocatable input sections and `.eh_frame` sections (whose
  // personality/LSDA relocations live outside ctx.inputSections) to restore
  // NEEDS_GOT for any candidate still referenced by an unsuppressed
  // GOT-generating relocation (e.g., an unmarked object or ineligible group).
  for (Symbol *sym : candidateSyms)
    sym->flags.fetch_and(~uint16_t(NEEDS_GOT), std::memory_order_relaxed);

  auto restoreUnsuppressedGot = [&](InputSection *s, bool checkSuppressed) {
    if (!s->isLive() || !(s->flags & SHF_ALLOC))
      return;
    ArrayRef<Relocation> relocs = s->relocs();
    for (size_t i = 0, e = relocs.size(); i != e; ++i) {
      const Relocation &r = relocs[i];
      if (!r.sym || !candidateSyms.contains(r.sym))
        continue;
      if (!needsGot(r.expr))
        continue;
      if (checkSuppressed && suppressedGotRoots.contains({s, i}))
        continue;
      r.sym->setFlags(NEEDS_GOT);
    }
  };
  for (InputSection *s : ctx.inputSections)
    restoreUnsuppressedGot(s, /*checkSuppressed=*/true);
  if (ctx.in.ehFrame)
    for (EhInputSection *s : ctx.in.ehFrame->sections)
      restoreUnsuppressedGot(s, /*checkSuppressed=*/false);

  // Non-DLS groups are tentatively folded without GOT entries and only checked
  // for PC-relative reach during Writer::finalizeAddressDependentContent. Mark
  // `.got` as having deferred entries so it remains resizable if any group
  // falls back to GOT[target] during address relaxation.
  if (hasEligibleNonDls)
    ctx.in.got->hasDeferredEntries.store(true, std::memory_order_relaxed);
}

// Predict exact relative byte offsets of every live SHF_DLS input section and
// output section within PT_DLS before final virtual address assignment.
//
// Shared GOT[anchor_k] entries must be allocated during
// Writer::finalizeSections before `.got`, `.relr.dls.dyn`, and `.rela.dyn` are
// finalized and before unused synthetic sections are stripped. Because final
// VAs are not assigned until later, this helper mirrors the deterministic
// PT_DLS layout rules and conservatively bails out (returning false, which
// degrades DLS groups to UnrelaxedGot) whenever any option or linker script
// construct could alter the layout after this point.
static bool computeStaticDlsOffsets(
    Ctx &ctx, OutputSection *&firstDlsOutSec,
    DenseMap<const InputSection *, uint64_t> &isecOffsets,
    DenseMap<const OutputSection *, std::pair<uint64_t, uint64_t>>
        &osecBounds) {
  firstDlsOutSec = nullptr;
  isecOffsets.clear();
  osecBounds.clear();

  // Bail out if section shuffling, symbol/call-graph/BP ordering, or linker
  // script INSERT commands are active, because sortInputSections and script
  // insertions run later and can change input section placement.
  if (!ctx.arg.shuffleSections.empty() || !ctx.arg.symbolOrderingFile.empty() ||
      !ctx.arg.callGraphProfile.empty() || ctx.arg.bpStartupFunctionSort ||
      ctx.arg.bpFunctionOrderForCompression ||
      ctx.arg.bpDataOrderForCompression ||
      !ctx.arg.bpCompressionSortSpecs.empty() ||
      !ctx.script->insertCommands.empty())
    return false;

  // Collect all live SHF_DLS output sections in script order while rejecting
  // custom section addresses (--section-start / addrExpr), non-input commands
  // inside SHF_DLS sections (such as symbol assignments or BYTE/FILL data),
  // and SECTIONS scripts with interleaved non-DLS commands, custom alignment
  // or LMA expressions, or orphan SHF_DLS sections.
  SmallVector<OutputSection *, 4> dlsOutSecs;
  bool seenDls = false;
  bool afterDls = false;
  for (SectionCommand *cmd : ctx.script->sectionCommands) {
    auto *osd = dyn_cast<OutputDesc>(cmd);
    if (!osd) {
      if (ctx.script->hasSectionsCommand && seenDls && !afterDls) {
        // Non-section command after the first SHF_DLS section: flag `afterDls`
        // so we bail out below if another SHF_DLS section follows it.
        afterDls = true;
      }
      continue;
    }
    OutputSection &osec = osd->osec;
    if (!((osec.flags & SHF_ALLOC) && (osec.flags & SHF_DLS))) {
      if (ctx.script->hasSectionsCommand && seenDls)
        afterDls = true;
      continue;
    }
    bool hasLiveInput = false;
    for (SectionCommand *sub : osec.commands) {
      auto *isd = dyn_cast<InputSectionDescription>(sub);
      if (!isd)
        return false;
      for (InputSection *isec : isd->sections)
        if (isec->isLive() && !isa<PotentialSpillSection>(isec))
          hasLiveInput = true;
    }
    if (!hasLiveInput)
      continue;
    if (osec.addrExpr || ctx.arg.sectionStartMap.contains(osec.name))
      return false;
    if (ctx.script->hasSectionsCommand &&
        (afterDls || osec.alignExpr || osec.subalignExpr || osec.lmaExpr ||
         osec.sectionIndex == UINT32_MAX))
      return false;
    seenDls = true;
    dlsOutSecs.push_back(&osec);
  }

  if (dlsOutSecs.empty())
    return false;

  // Without an explicit SECTIONS script, order SHF_DLS output sections using
  // the same getSectionRank stable sort that Writer will apply.
  if (!ctx.script->hasSectionsCommand) {
    llvm::stable_sort(dlsOutSecs, [&](OutputSection *a, OutputSection *b) {
      return getSectionRank(ctx, *a) < getSectionRank(ctx, *b);
    });
  }

  // Verify that all SHT_PROGBITS SHF_DLS sections precede all SHT_NOBITS
  // SHF_DLS sections so consecutive NOBITS layout matches
  // LinkerScript::assignOffsets, and compute the segment's p_align (`pAlign`).
  bool seenNobits = false;
  uint64_t pAlign = 1;
  for (OutputSection *osec : dlsOutSecs) {
    if (osec->type == SHT_NOBITS)
      seenNobits = true;
    else if (seenNobits)
      return false;
    pAlign = std::max<uint64_t>(pAlign, osec->addralign);
  }

  // Simulate intra-PT_DLS offset assignment starting at 0. Aligning the first
  // output section to max(addralign, pAlign) matches Writer::assignAddresses,
  // where the first section in PT_DLS inherits the segment's p_align so every
  // subsequent section's alignment padding matches the final VA layout.
  firstDlsOutSec = dlsOutSecs.front();
  uint64_t dot = 0;
  for (size_t idx = 0; idx != dlsOutSecs.size(); ++idx) {
    OutputSection *osec = dlsOutSecs[idx];
    uint64_t secAlign = idx == 0 ? std::max<uint64_t>(osec->addralign, pAlign)
                                 : osec->addralign;
    dot = alignToPowerOf2(dot, secAlign);
    uint64_t osecStart = dot;
    for (SectionCommand *sub : osec->commands) {
      auto *isd = cast<InputSectionDescription>(sub);
      for (InputSection *isec : isd->sections) {
        if (!isec->isLive() || isa<PotentialSpillSection>(isec))
          continue;
        dot = alignToPowerOf2(dot, isec->addralign());
        isecOffsets[isec] = dot;
        dot += isec->getSize();
      }
    }
    osecBounds[osec] = {osecStart, dot};
  }
  return true;
}

// Ensure `sym` has auxiliary storage and an allocated slot in `.got`.
static void ensureSymbolInGot(Ctx &ctx, Symbol &sym) {
  if (sym.auxIdx == 0)
    sym.allocateAux(ctx);
  if (!sym.isInGot(ctx))
    addGotEntry(ctx, sym);
}

// Stage 2 (called from Writer::finalizeSections before
// removeUnusedSyntheticSections): assign relaxation modes, synthesize shared
// GOT[anchor_k] entries for eligible SHF_DLS groups, finalize `.relr.dls.dyn`,
// and peel the fail-fast R_*_DLS_RELATIVE sentinel.
void elf::finalizeDlsGotAndSentinel(Ctx &ctx) {
  const DlsRelaxHooks *hooks = ctx.target->getDlsRelaxHooks();
  if (DlsRelaxState *state = ctx.dlsRelax) {
    assert(hooks && "dlsRelax state requires target hooks");
    OutputSection *firstDlsOutSec = nullptr;
    DenseMap<const InputSection *, uint64_t> dlsIsecOff;
    DenseMap<const OutputSection *, std::pair<uint64_t, uint64_t>>
        dlsOsecBounds;
    bool hasStaticDlsLayout = false;

    // Only attempt static PT_DLS layout prediction if at least one eligible
    // SHF_DLS group exists and the target supports R_*_DLS_RELATIVE.
    bool anyEligibleDls = llvm::any_of(state->trees, [](const DlsGroupTree &t) {
      return t.eligible && t.target && isDlsSymbol(*t.target);
    });
    if (anyEligibleDls && ctx.target->dlsRelativeRel != 0)
      hasStaticDlsLayout = computeStaticDlsOffsets(ctx, firstDlsOutSec,
                                                   dlsIsecOff, dlsOsecBounds);

    struct CandidateDlsTree {
      uint64_t varOff;
      uint32_t treeIdx;
    };
    SmallVector<CandidateDlsTree, 0> dlsCandidates;

    // Three-way dispatch over all discovered marker groups:
    //   1. Ineligible groups stay UnrelaxedGot targeting GOT[target].
    //   2. Eligible non-DLS groups tentatively enter NonDlsZeroGot with their
    //      GOT relocation(s) suppressed to R_NONE until range verification in
    //      relaxDlsNonDlsGroups.
    //   3. Eligible SHF_DLS groups resolve their predicted intra-PT_DLS offset
    //      (handling both regular section symbols and output-section Anchor
    //      symbols such as __start_*/__stop_*) and queue for anchor sharing,
    //      falling back to UnrelaxedGot if static layout is unavailable.
    for (uint32_t i = 0, e = state->trees.size(); i != e; ++i) {
      DlsGroupTree &tree = state->trees[i];
      if (!tree.eligible) {
        tree.mode = DlsGroupMode::UnrelaxedGot;
        tree.gotSym = tree.target;
        continue;
      }

      if (!isDlsSymbol(*tree.target)) {
        // Non-DLS group: suppress GOT relocation expressions tentatively; range
        // will be verified once addresses are assigned in relaxDlsNonDlsGroups.
        tree.mode = DlsGroupMode::NonDlsZeroGot;
        tree.sec->relocs()[tree.rootRelocIdx].expr = R_NONE;
        if (hooks->suppressLoadRelocsForNonDls)
          for (const DlsLoadNode &load : tree.loads)
            tree.sec->relocs()[load.loadRelocIdx].expr = R_NONE;
        continue;
      }

      if (!hasStaticDlsLayout) {
        ensureSymbolInGot(ctx, *tree.target);
        tree.mode = DlsGroupMode::UnrelaxedGot;
        tree.gotSym = tree.target;
        continue;
      }

      auto &def = cast<Defined>(*tree.target);
      uint64_t varOff = 0;
      if (def.section && def.section->kind() == InputSection::Anchor) {
        // Output-section boundary symbols (__start_* / __stop_*) are anchored
        // on the OutputSection's synthetic Anchor section, with value == -1
        // denoting the section end offset.
        const OutputSection *osec = def.section->parent;
        auto bIt = dlsOsecBounds.find(osec);
        if (bIt == dlsOsecBounds.end()) {
          ensureSymbolInGot(ctx, *tree.target);
          tree.mode = DlsGroupMode::UnrelaxedGot;
          tree.gotSym = tree.target;
          continue;
        }
        varOff = def.value == uint64_t(-1) ? bIt->second.second
                                           : (bIt->second.first + def.value);
      } else if (def.section) {
        auto offIt = dlsIsecOff.find(def.section);
        if (offIt == dlsIsecOff.end()) {
          ensureSymbolInGot(ctx, *tree.target);
          tree.mode = DlsGroupMode::UnrelaxedGot;
          tree.gotSym = tree.target;
          continue;
        }
        varOff = offIt->second + def.value;
      } else {
        ensureSymbolInGot(ctx, *tree.target);
        tree.mode = DlsGroupMode::UnrelaxedGot;
        tree.gotSym = tree.target;
        continue;
      }
      dlsCandidates.push_back({varOff, i});
    }

    // Greedy reverse-anchor allocation for eligible SHF_DLS groups:
    // Sort candidates deterministically by ascending intra-PT_DLS offset (with
    // canonical section and relocation indices as tie-breakers), then reuse the
    // nearest preceding anchor within `anchorMaxSpan` whose delta is accepted
    // by all dependent uses in the group. When no existing anchor fits, mint a
    // new hidden local Defined anchor symbol anchored on
    // `firstDlsOutSec->anchor` at `varOff + bias` with a single shared GOT
    // slot.
    if (!dlsCandidates.empty()) {
      llvm::sort(dlsCandidates, [&](const CandidateDlsTree &a,
                                    const CandidateDlsTree &b) {
        const DlsGroupTree &ta = state->trees[a.treeIdx];
        const DlsGroupTree &tb = state->trees[b.treeIdx];
        return std::make_tuple(a.varOff, ta.secOrderIdx, ta.rootRelocIdx) <
               std::make_tuple(b.varOff, tb.secOrderIdx, tb.rootRelocIdx);
      });

      struct AnchorInfo {
        uint64_t off;
        Defined *sym;
      };
      SmallVector<AnchorInfo, 4> anchors;
      const uint64_t maxSpan = hooks->anchorMaxSpan;
      const uint64_t bias = hooks->anchorBias;

      for (const CandidateDlsTree &cand : dlsCandidates) {
        DlsGroupTree &tree = state->trees[cand.treeIdx];
        uint64_t varOff = cand.varOff;

        // Scan anchors in reverse (descending `anc.off`) so we check the
        // closest preceding anchor first and can stop as soon as `span`
        // exceeds `maxSpan`.
        Defined *chosenSym = nullptr;
        int64_t chosenDelta = 0;
        for (const AnchorInfo &anc : llvm::reverse(anchors)) {
          if (varOff < anc.off)
            continue;
          uint64_t span = varOff - anc.off;
          if (span > maxSpan)
            break;
          if (canTreeUseDlsDelta(*hooks, tree, static_cast<int64_t>(span))) {
            chosenSym = anc.sym;
            chosenDelta = static_cast<int64_t>(span);
            break;
          }
        }

        // No existing anchor satisfied every dependent use in this group;
        // allocate a new shared anchor at `varOff + bias` if delta == 0 fits.
        if (!chosenSym && canTreeUseDlsDelta(*hooks, tree, 0)) {
          Defined *ancSym = makeDefined(ctx.internalFile, "", STB_LOCAL,
                                        STV_HIDDEN, STT_NOTYPE, varOff + bias,
                                        /*size=*/0, &firstDlsOutSec->anchor);
          ensureSymbolInGot(ctx, *ancSym);
          anchors.push_back({varOff, ancSym});
          chosenSym = ancSym;
          chosenDelta = 0;
        }

        if (chosenSym) {
          tree.mode = DlsGroupMode::DlsAnchor;
          tree.delta = chosenDelta;
          tree.gotSym = chosenSym;
          tree.sec->relocs()[tree.rootRelocIdx].sym = chosenSym;
        } else {
          // Even delta == 0 cannot be encoded (e.g., an out-of-range dependent
          // addend); keep a dedicated GOT[target] entry instead.
          ensureSymbolInGot(ctx, *tree.target);
          tree.mode = DlsGroupMode::UnrelaxedGot;
          tree.delta = 0;
          tree.gotSym = tree.target;
        }
      }
    }
  }

  // Finalize `.relr.dls.dyn` and peel the fail-fast R_*_DLS_RELATIVE sentinel.
  // This runs after anchor sharing so all newly added GOT[anchor_k] and
  // fallback GOT[target] DLS relocations are already included in `dlsRelrDyn`.
  // Emitting at least one explicit R_*_DLS_RELATIVE relocation in `.rela.dyn`
  // ensures dynamic linkers that do not understand DT_DLS_RELR fail fast
  // rather than silently leaving DLS pointers unrelocated.
  if (ctx.in.dlsRelrDyn) {
    ctx.in.dlsRelrDyn->finalizeContents();
    const bool hasLiveDls =
        llvm::any_of(ctx.inputSections, [](InputSection *s) {
          return s->isLive() && (s->flags & SHF_ALLOC) && (s->flags & SHF_DLS);
        });
    if (hasLiveDls && !ctx.arg.relocatable && !ctx.arg.zDlsNoSentinel &&
        ctx.hasDynsym &&
        !ctx.hasDlsRelativeReloc.load(std::memory_order_relaxed)) {
      if (ctx.target->dlsRelativeRel == 0) {
        Err(ctx) << "target does not support R_*_DLS_RELATIVE relocations";
      } else {
        auto &packed = ctx.in.dlsRelrDyn->relocs;
        if (!packed.empty()) {
          // Deterministically peel the last relocation in canonical
          // (inputSectionIndex, offset) order so output is independent of
          // parallel scan thread scheduling.
          DenseMap<const InputSection *, size_t> secOrder;
          secOrder.reserve(ctx.inputSections.size());
          for (size_t i = 0, e = ctx.inputSections.size(); i != e; ++i)
            secOrder[ctx.inputSections[i]] = i + 1;
          auto best = llvm::max_element(packed, [&](const RelativeReloc &a,
                                                    const RelativeReloc &b) {
            return std::make_tuple(secOrder.lookup(a.inputSec),
                                   a.inputSec->relocs()[a.relocIdx].offset) <
                   std::make_tuple(secOrder.lookup(b.inputSec),
                                   b.inputSec->relocs()[b.relocIdx].offset);
          });
          InputSection &isec = *best->inputSec;
          Relocation &r = isec.relocs()[best->relocIdx];
          ctx.in.relaDyn->addReloc({ctx.target->dlsRelativeRel, &isec, r.offset,
                                    false, *r.sym, r.addend, r.expr});
          // For RELA targets (`!writeAddends`), clear the input relocation so
          // the addend is not also written into the section contents.
          if (!ctx.arg.writeAddends)
            r.expr = R_NONE;
          packed.erase(best);
        } else {
          // Module defines SHF_DLS sections without any local packed DLS
          // relocations (for example, exported data referenced only via
          // GLOB_DAT or dlsym): synthesize a dedicated dummy GOT slot to host
          // the fail-fast R_*_DLS_RELATIVE sentinel.
          uint64_t off = ctx.in.got->addDlsSentinelEntry();
          ctx.in.relaDyn->addReloc({ctx.target->dlsRelativeRel,
                                    ctx.in.got.get(), off, false, *ctx.dummySym,
                                    0, R_ADDEND});
        }
        ctx.hasDlsRelativeReloc.store(true, std::memory_order_relaxed);
      }
    }
  }
}

// Stage 3 (called each iteration of Writer::finalizeAddressDependentContent):
// verify PC-relative reach for every tentative NonDlsZeroGot group once real
// section and symbol addresses are known, reverting out-of-range groups to
// UnrelaxedGot with on-demand GOT allocation.
bool elf::relaxDlsNonDlsGroups(Ctx &ctx) {
  DlsRelaxState *state = ctx.dlsRelax;
  if (!state)
    return false;
  const DlsRelaxHooks *hooks = ctx.target->getDlsRelaxHooks();
  assert(hooks && "dlsRelax state requires target hooks");

  bool changed = false;
  for (DlsGroupTree &tree : state->trees) {
    if (tree.mode != DlsGroupMode::NonDlsZeroGot)
      continue;
    OutputSection *osec = tree.sec->getOutputSection();
    if (!osec)
      continue;
    uint64_t secAddr = osec->addr + tree.sec->outSecOff;
    uint64_t targetVA = tree.target->getVA(ctx, 0);
    if (hooks->canFoldNonDlsGroup(ctx, tree, secAddr, targetVA))
      continue;

    // Out of PC-relative range: revert to a real GOT access and allocate
    // GOT[target] on demand; Writer's relaxation loop resizes `.got`,
    // `.rela.dyn`/`.relr.dyn`, and `.dynamic` on this pass.
    tree.mode = DlsGroupMode::UnrelaxedGot;
    tree.delta = 0;
    tree.gotSym = tree.target;
    RelExpr fallbackExpr = tree.origRootExpr;
    // Downgrade R_RELAX_GOT_PC{,_NOPIC} to R_GOT_PC so standard target GOT
    // relaxation does not re-attempt a PC-relative fold that is out of range
    // or incompatible with the unrelaxed dependent uses.
    if (fallbackExpr == R_RELAX_GOT_PC || fallbackExpr == R_RELAX_GOT_PC_NOPIC)
      fallbackExpr = R_GOT_PC;
    tree.sec->relocs()[tree.rootRelocIdx].expr = fallbackExpr;
    if (hooks->suppressLoadRelocsForNonDls)
      for (const DlsLoadNode &load : tree.loads)
        tree.sec->relocs()[load.loadRelocIdx].expr = load.origLoadExpr;
    if (!tree.target->isInGot(ctx)) {
      ensureSymbolInGot(ctx, *tree.target);
      changed = true;
    }
  }
  return changed;
}

// Stage 4 (called at the end of target relocateAlloc after standard
// relocations have been applied): patch instructions and dependent offsets for
// all validated DLS and non-DLS marker groups in `sec`.
void elf::applyDlsRelaxations(Ctx &ctx, InputSection &sec, uint8_t *buf) {
  DlsRelaxState *state = ctx.dlsRelax;
  if (!state)
    return;
  auto it = state->secTrees.find(&sec);
  if (it == state->secTrees.end())
    return;
  const DlsRelaxHooks *hooks = ctx.target->getDlsRelaxHooks();
  assert(hooks && "dlsRelax state requires target hooks");

  uint64_t secAddr = sec.getOutputSection()->addr + sec.outSecOff;
  for (uint32_t treeIdx : it->second) {
    const DlsGroupTree &tree = state->trees[treeIdx];
    if (!tree.valid)
      continue;
    if (tree.mode == DlsGroupMode::NonDlsZeroGot) {
      hooks->applyNonDlsZeroGotGroup(ctx, tree, secAddr, buf);
    } else {
      // Cross-check the predicted anchor delta against the final PT_DLS layout:
      // since `gotSym` is placed at `anchorOff + anchorBias`, `targetVA +
      // anchorBias - gotSymVA` must equal `tree.delta`.
      if (tree.mode == DlsGroupMode::DlsAnchor) {
        uint64_t actualDelta = tree.target->getVA(ctx, 0) + hooks->anchorBias -
                               tree.gotSym->getVA(ctx, 0);
        if (actualDelta != uint64_t(tree.delta)) {
          Err(ctx) << "internal linker error: predicted intra-PT_DLS offset "
                      "diverged from final PT_DLS layout";
          continue;
        }
      }
      hooks->applyGotOrAnchorGroup(ctx, tree, buf);
    }
  }
}
