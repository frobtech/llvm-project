//===- X86_64.cpp ---------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "DlsRelax.h"
#include "OutputSections.h"
#include "RelocScan.h"
#include "Relocations.h"
#include "Symbols.h"
#include "SyntheticSections.h"
#include "Target.h"
#include "TargetImpl.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/MathExtras.h"

using namespace llvm;
using namespace llvm::object;
using namespace llvm::support::endian;
using namespace llvm::ELF;
using namespace lld;
using namespace lld::elf;

namespace {
class X86_64 : public TargetInfo {
public:
  X86_64(Ctx &);
  void initTargetSpecificSections() override;
  RelExpr getRelExpr(RelType type, const Symbol &s,
                     const uint8_t *loc) const override;
  RelType getDynRel(RelType type) const override;
  void writeGotPltHeader(uint8_t *buf) const override;
  void writeGotPlt(uint8_t *buf, const Symbol &s) const override;
  void writeIgotPlt(uint8_t *buf, const Symbol &s) const override;
  void writePltHeader(uint8_t *buf) const override;
  void writePlt(uint8_t *buf, const Symbol &sym,
                uint64_t pltEntryAddr) const override;
  void relocate(uint8_t *loc, const Relocation &rel,
                uint64_t val) const override;
  int64_t getImplicitAddend(const uint8_t *buf, RelType type) const override;
  void applyJumpInstrMod(uint8_t *loc, JumpModType type,
                         unsigned size) const override;
  RelExpr adjustGotPcExpr(RelType type, int64_t addend,
                          const uint8_t *loc) const override;
  void relocateAlloc(InputSection &sec, uint8_t *buf) const override;
  bool adjustPrologueForCrossSplitStack(uint8_t *loc, uint8_t *end,
                                        uint8_t stOther) const override;
  bool deleteFallThruJmpInsn(InputSection &is,
                             InputSection *nextIS) const override;
  bool relaxOnce(int pass) const override;
  void relaxCFIJumpTables() const override;
  void applyBranchToBranchOpt() const override;
  void scanSectionImpl(InputSection &sec, ArrayRef<Elf_Rela> rels,
                       unsigned shard) override;
  const DlsRelaxHooks *getDlsRelaxHooks() const override;

private:
  void relaxTlsGdToLe(uint8_t *loc, const Relocation &rel, uint64_t val) const;
  void relaxTlsGdToIe(uint8_t *loc, const Relocation &rel, uint64_t val) const;
  void relaxTlsLdToLe(uint8_t *loc, const Relocation &rel, uint64_t val) const;
  void relaxTlsIeToLe(uint8_t *loc, const Relocation &rel, uint64_t val) const;
};
} // namespace

X86_64::X86_64(Ctx &ctx) : TargetInfo(ctx) {
  copyRel = R_X86_64_COPY;
  gotRel = R_X86_64_GLOB_DAT;
  pltRel = R_X86_64_JUMP_SLOT;
  relativeRel = R_X86_64_RELATIVE;
  dlsRelativeRel = R_X86_64_DLS_RELATIVE;
  iRelativeRel = R_X86_64_IRELATIVE;
  symbolicRel = ctx.arg.is64 ? R_X86_64_64 : R_X86_64_32;
  tlsDescRel = R_X86_64_TLSDESC;
  tlsGotRel = R_X86_64_TPOFF64;
  tlsModuleIndexRel = R_X86_64_DTPMOD64;
  tlsOffsetRel = R_X86_64_DTPOFF64;
  gotBaseSymInGotPlt = true;
  gotEntrySize = 8;
  pltHeaderSize = 16;
  pltEntrySize = 16;
  ipltEntrySize = 16;
  trapInstr = {0xcc, 0xcc, 0xcc, 0xcc}; // 0xcc = INT3
  // This is vector of NOP instructions of sizes from 1 to 8 bytes.  The
  // appropriately sized instructions are used to fill the gaps between
  // sections which are executed during fall through.
  nopInstrs = {{0x90},
               {0x66, 0x90},
               {0x0f, 0x1f, 0x00},
               {0x0f, 0x1f, 0x40, 0x00},
               {0x0f, 0x1f, 0x44, 0x00, 0x00},
               {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00},
               {0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00},
               {0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
               {0x66, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00}};

  // Align to the large page size (known as a superpage or huge page).
  // FreeBSD automatically promotes large, superpage-aligned allocations.
  defaultImageBase = 0x200000;
}

// Opcodes for the different X86_64 jmp instructions.
enum JmpInsnOpcode : uint32_t {
  J_JMP_32,
  J_JNE_32,
  J_JE_32,
  J_JG_32,
  J_JGE_32,
  J_JB_32,
  J_JBE_32,
  J_JL_32,
  J_JLE_32,
  J_JA_32,
  J_JAE_32,
  J_UNKNOWN,
};

// Given the first (optional) and second byte of the insn's opcode, this
// returns the corresponding enum value.
static JmpInsnOpcode getJmpInsnType(const uint8_t *first,
                                    const uint8_t *second) {
  if (*second == 0xe9)
    return J_JMP_32;

  if (first == nullptr)
    return J_UNKNOWN;

  if (*first == 0x0f) {
    switch (*second) {
    case 0x84:
      return J_JE_32;
    case 0x85:
      return J_JNE_32;
    case 0x8f:
      return J_JG_32;
    case 0x8d:
      return J_JGE_32;
    case 0x82:
      return J_JB_32;
    case 0x86:
      return J_JBE_32;
    case 0x8c:
      return J_JL_32;
    case 0x8e:
      return J_JLE_32;
    case 0x87:
      return J_JA_32;
    case 0x83:
      return J_JAE_32;
    }
  }
  return J_UNKNOWN;
}

// Return the relocation index for input section IS with a specific Offset.
// Returns the maximum size of the vector if no such relocation is found.
static unsigned getRelocationWithOffset(const InputSection &is,
                                        uint64_t offset) {
  unsigned size = is.relocs().size();
  for (unsigned i = size - 1; i + 1 > 0; --i) {
    if (is.relocs()[i].offset == offset && is.relocs()[i].expr != R_NONE)
      return i;
  }
  return size;
}

// Returns true if R corresponds to a relocation used for a jump instruction.
// TODO: Once special relocations for relaxable jump instructions are available,
// this should be modified to use those relocations.
static bool isRelocationForJmpInsn(Relocation &R) {
  return R.type == R_X86_64_PLT32 || R.type == R_X86_64_PC32 ||
         R.type == R_X86_64_PC8;
}

// Return true if Relocation R points to the first instruction in the
// next section.
// TODO: Delete this once psABI reserves a new relocation type for fall thru
// jumps.
static bool isFallThruRelocation(InputSection &is, InputSection *nextIS,
                                 Relocation &r) {
  if (!isRelocationForJmpInsn(r))
    return false;

  uint64_t addrLoc = is.getOutputSection()->addr + is.outSecOff + r.offset;
  uint64_t targetOffset = is.getRelocTargetVA(is.getCtx(), r, addrLoc);

  // If this jmp is a fall thru, the target offset is the beginning of the
  // next section.
  uint64_t nextSectionOffset =
      nextIS->getOutputSection()->addr + nextIS->outSecOff;
  return (addrLoc + 4 + targetOffset) == nextSectionOffset;
}

// Return the jmp instruction opcode that is the inverse of the given
// opcode.  For example, JE inverted is JNE.
static JmpInsnOpcode invertJmpOpcode(const JmpInsnOpcode opcode) {
  switch (opcode) {
  case J_JE_32:
    return J_JNE_32;
  case J_JNE_32:
    return J_JE_32;
  case J_JG_32:
    return J_JLE_32;
  case J_JGE_32:
    return J_JL_32;
  case J_JB_32:
    return J_JAE_32;
  case J_JBE_32:
    return J_JA_32;
  case J_JL_32:
    return J_JGE_32;
  case J_JLE_32:
    return J_JG_32;
  case J_JA_32:
    return J_JBE_32;
  case J_JAE_32:
    return J_JB_32;
  default:
    return J_UNKNOWN;
  }
}

// Deletes direct jump instruction in input sections that jumps to the
// following section as it is not required.  If there are two consecutive jump
// instructions, it checks if they can be flipped and one can be deleted.
// For example:
// .section .text
// a.BB.foo:
//    ...
//    10: jne aa.BB.foo
//    16: jmp bar
// aa.BB.foo:
//    ...
//
// can be converted to:
// a.BB.foo:
//   ...
//   10: je bar  #jne flipped to je and the jmp is deleted.
// aa.BB.foo:
//   ...
bool X86_64::deleteFallThruJmpInsn(InputSection &is,
                                   InputSection *nextIS) const {
  const unsigned sizeOfDirectJmpInsn = 5;

  if (nextIS == nullptr)
    return false;

  if (is.getSize() < sizeOfDirectJmpInsn)
    return false;

  // If this jmp insn can be removed, it is the last insn and the
  // relocation is 4 bytes before the end.
  unsigned rIndex = getRelocationWithOffset(is, is.getSize() - 4);
  if (rIndex == is.relocs().size())
    return false;

  Relocation &r = is.relocs()[rIndex];

  // Check if the relocation corresponds to a direct jmp.
  const uint8_t *secContents = is.content().data();
  // If it is not a direct jmp instruction, there is nothing to do here.
  if (*(secContents + r.offset - 1) != 0xe9)
    return false;

  if (isFallThruRelocation(is, nextIS, r)) {
    // This is a fall thru and can be deleted.
    r.expr = R_NONE;
    r.offset = 0;
    is.drop_back(sizeOfDirectJmpInsn);
    is.nopFiller = true;
    return true;
  }

  // Now, check if flip and delete is possible.
  const unsigned sizeOfJmpCCInsn = 6;
  // To flip, there must be at least one JmpCC and one direct jmp.
  if (is.getSize() < sizeOfDirectJmpInsn + sizeOfJmpCCInsn)
    return false;

  unsigned rbIndex =
      getRelocationWithOffset(is, (is.getSize() - sizeOfDirectJmpInsn - 4));
  if (rbIndex == is.relocs().size())
    return false;

  Relocation &rB = is.relocs()[rbIndex];

  const uint8_t *jmpInsnB = secContents + rB.offset - 1;
  JmpInsnOpcode jmpOpcodeB = getJmpInsnType(jmpInsnB - 1, jmpInsnB);
  if (jmpOpcodeB == J_UNKNOWN)
    return false;

  if (!isFallThruRelocation(is, nextIS, rB))
    return false;

  // jmpCC jumps to the fall thru block, the branch can be flipped and the
  // jmp can be deleted.
  JmpInsnOpcode jInvert = invertJmpOpcode(jmpOpcodeB);
  if (jInvert == J_UNKNOWN)
    return false;
  auto *aux = make<RelaxAux>();
  aux->jumpInstrMod = {rB.offset - 1, jInvert, 4};
  is.setRelaxAux(aux);
  // Move R's values to rB except the offset.
  rB = {r.expr, r.type, rB.offset, r.addend, r.sym};
  // Cancel R
  r.expr = R_NONE;
  r.offset = 0;
  is.drop_back(sizeOfDirectJmpInsn);
  is.nopFiller = true;
  return true;
}

void X86_64::relaxCFIJumpTables() const {
  // Relax CFI jump tables.
  // - Split jump table into pieces and place target functions inside the jump
  //   table if small enough.
  // - Move jump table before last called function and delete last branch
  //   instruction.
  DenseMap<InputSection *, SmallVector<InputSection *, 0>> sectionReplacements;
  SmallVector<InputSection *, 0> storage;
  for (OutputSection *osec : ctx.outputSections) {
    if (!(osec->flags & SHF_EXECINSTR))
      continue;
    for (InputSection *sec : getInputSections(*osec, storage)) {
      if (sec->type != SHT_LLVM_CFI_JUMP_TABLE || sec->entsize == 0 ||
          sec->size % sec->entsize != 0)
        continue;

      // We're going to replace the jump table with this list of sections. This
      // list will be made up of slices of the original section and function
      // bodies that were moved into the jump table.
      SmallVector<InputSection *, 0> replacements;

      // r is the only relocation in a jump table entry. Figure out whether it
      // is a branch pointing to the start of a statically known section that
      // hasn't already been moved while processing a different jump table
      // section, and if so return it.
      auto getMovableSection = [&](Relocation &r) -> InputSection * {
        if (r.type != R_X86_64_PC32 && r.type != R_X86_64_PLT32)
          return nullptr;
        auto *sym = dyn_cast<Defined>(r.sym);
        if (!sym || sym->isPreemptible || sym->isGnuIFunc() ||
            sym->value + r.addend != -4ull) // Usual addend for branch targets.
          return nullptr;
        if (!sym->section || !sym->section->isDirectToOS())
          return nullptr;
        auto *target = sym->section;
        return sectionReplacements.count(target) ? nullptr : target;
      };

      // Figure out the movable section for the last entry. We do this first
      // because the last entry controls which output section the jump table is
      // placed into, which affects move eligibility for other sections.
      auto *lastSec = [&]() -> InputSection * {
        // If the jump table section is more aligned than the entry size, skip
        // this because there's no guarantee that we'll be able to emit a
        // padding section that places the last entry at a correctly aligned
        // address.
        if (sec->addralign() > sec->entsize)
          return nullptr;

        auto rels = sec->relocs();
        if (rels.empty() || rels.back().offset < sec->size - sec->entsize)
          return nullptr;
        if (rels.size() >= 2 &&
            rels[rels.size() - 2].offset >= sec->size - sec->entsize)
          return nullptr;
        return getMovableSection(rels.back());
      }();
      OutputSection *targetOutputSec;
      if (lastSec) {
        // If the last section is more aligned than the jump table, we need
        // to emit a padding section before the jump table to ensure that the
        // last section ends up at the correct alignment.
        if (lastSec->addralign() > sec->addralign()) {
          // We need to add enough padding to make this equal to zero.
          size_t mod = (sec->size - sec->entsize) % lastSec->addralign();
          if (mod != 0) {
            auto *pad = make<PaddingSection>(ctx, lastSec->addralign() - mod,
                                             lastSec->getParent());
            pad->p2align = lastSec->p2align;
            replacements.push_back(pad);
          } else {
            sec->p2align = lastSec->p2align;
          }
        }

        // We've already decided to move the output section so make sure that we
        // don't try to move it again.
        sectionReplacements[lastSec] = {};
        targetOutputSec = lastSec->getParent();
      } else {
        targetOutputSec = sec->getParent();
      }

      // First, push the original jump table section. This is only so that it
      // can act as a relocation target. Later on, we will set the size of the
      // jump table section to 0 so that the slices and moved function bodies
      // become the actual relocation targets.
      replacements.push_back(sec);

      // Add the slice [begin, end) of the original section to the replacement
      // list. [rbegin, rend) is the slice of the relocation list that covers
      // [begin, end).
      auto addSectionSlice = [&](size_t begin, size_t end, Relocation *rbegin,
                                 Relocation *rend) {
        auto *slice = make<InputSection>(
            sec->file, sec->name(), sec->type, sec->flags, sec->entsize,
            sec->entsize,
            sec->contentMaybeDecompress().slice(begin, end - begin));
        for (const Relocation &r : ArrayRef<Relocation>(rbegin, rend)) {
          slice->relocations.push_back(
              Relocation{r.expr, r.type, r.offset - begin, r.addend, r.sym});
        }
        replacements.push_back(slice);
      };

      // Walk the jump table entries other than the last one looking for
      // sections that are small enough to be moved into the jump table and in
      // the same section as the jump table's destination.
      size_t begin = 0, cur = 0;
      Relocation *rbegin = sec->relocs().begin(), *rcur = rbegin;
      while (cur != sec->size - sec->entsize) {
        size_t next = cur + sec->entsize;
        Relocation *rnext = rcur;
        while (rnext != sec->relocs().end() && rnext->offset < next)
          ++rnext;
        if (rcur + 1 == rnext) {
          if (InputSection *target = getMovableSection(*rcur);
              target && target->size != 0 && target->size <= sec->entsize &&
              target->addralign() <= sec->entsize &&
              target->getParent() == targetOutputSec) {
            // Okay, we found a small enough section. Move it into the jump
            // table. First add a slice for the unmodified jump table entries
            // before this one. This slice may be of zero size if two
            // consecutive functions are moved to the jump table, and is
            // used to correctly align the target function.
            addSectionSlice(begin, cur, rbegin, rcur);
            // Add the target to our replacement list, and set the target's
            // replacement list to the empty list. This removes it from its
            // original position and adds it here, as well as causing
            // future getMovableSection() queries to return nullptr.
            replacements.push_back(target);
            sectionReplacements[target] = {};
            begin = next;
            rbegin = rnext;
          }
        }
        cur = next;
        rcur = rnext;
      }

      // Finally, process the last entry. If it is movable, move the entire
      // jump table behind it and delete the last entry (so that the last
      // function's body acts as the last jump table entry), otherwise leave the
      // jump table where it is and keep the last entry.
      if (lastSec) {
        addSectionSlice(begin, cur, rbegin, rcur);
        replacements.push_back(lastSec);
        sectionReplacements[sec] = {};
        for (auto *s : replacements)
          s->parent = lastSec->parent;
        sectionReplacements[lastSec] = std::move(replacements);
      } else {
        addSectionSlice(begin, sec->size, rbegin, sec->relocs().end());
        for (auto *s : replacements)
          s->parent = sec->parent;
        sectionReplacements[sec] = std::move(replacements);
      }

      // Everything from the original section has been recreated, so delete the
      // original contents.
      sec->relocations.clear();
      sec->size = 0;
    }
  }

  if (sectionReplacements.empty())
    return;

  // Now that we have the complete mapping of replacements, go through the input
  // section lists and apply the replacements.
  for (OutputSection *osec : ctx.outputSections) {
    if (!(osec->flags & SHF_EXECINSTR))
      continue;
    for (SectionCommand *cmd : osec->commands) {
      auto *isd = dyn_cast<InputSectionDescription>(cmd);
      if (!isd)
        continue;
      SmallVector<InputSection *, 0> newSections;
      for (auto *sec : isd->sections) {
        auto i = sectionReplacements.find(sec);
        if (i == sectionReplacements.end())
          newSections.push_back(sec);
        else
          newSections.append(i->second.begin(), i->second.end());
      }
      isd->sections = std::move(newSections);
    }
  }
}

bool X86_64::relaxOnce(int pass) const {
  uint64_t minVA = UINT64_MAX, maxVA = 0;
  for (OutputSection *osec : ctx.outputSections) {
    if (!(osec->flags & SHF_ALLOC))
      continue;
    minVA = std::min(minVA, osec->addr);
    maxVA = std::max(maxVA, osec->addr + osec->size);
  }
  // If the max VA is under 2^31, GOTPCRELX relocations cannot overflow. In
  // -pie/-shared, the condition can be relaxed to test the max VA difference as
  // there is no R_RELAX_GOT_PC_NOPIC.
  if (isUInt<31>(maxVA) || (isUInt<31>(maxVA - minVA) && ctx.arg.isPic))
    return false;

  SmallVector<InputSection *, 0> storage;
  bool changed = false;
  for (OutputSection *osec : ctx.outputSections) {
    if (!(osec->flags & SHF_EXECINSTR))
      continue;
    for (InputSection *sec : getInputSections(*osec, storage)) {
      for (Relocation &rel : sec->relocs()) {
        if (rel.expr != R_RELAX_GOT_PC && rel.expr != R_RELAX_GOT_PC_NOPIC)
          continue;
        assert(rel.addend == -4);

        Relocation rel1 = rel;
        rel1.addend = rel.expr == R_RELAX_GOT_PC_NOPIC ? 0 : -4;
        uint64_t v = sec->getRelocTargetVA(ctx, rel1,
                                           sec->getOutputSection()->addr +
                                               sec->outSecOff + rel.offset);
        if (isInt<32>(v))
          continue;
        if (rel.sym->auxIdx == 0) {
          rel.sym->allocateAux(ctx);
          addGotEntry(ctx, *rel.sym);
          changed = true;
        }
        rel.expr = R_GOT_PC;
      }
    }
  }
  return changed;
}

void X86_64::initTargetSpecificSections() {
  if (ctx.arg.andFeatures & GNU_PROPERTY_X86_FEATURE_1_IBT) {
    ctx.in.ibtPlt = std::make_unique<IBTPltSection>(ctx);
    ctx.inputSections.push_back(ctx.in.ibtPlt.get());
  }
}

// Only needed to support relocations used by relocateNonAlloc and relocateEh.
RelExpr X86_64::getRelExpr(RelType type, const Symbol &s,
                           const uint8_t *loc) const {
  switch (type) {
  case R_X86_64_8:
  case R_X86_64_16:
  case R_X86_64_32:
  case R_X86_64_32S:
  case R_X86_64_64:
    return R_ABS;
  case R_X86_64_SIZE32:
  case R_X86_64_SIZE64:
    return R_SIZE;
  case R_X86_64_DTPOFF32:
  case R_X86_64_DTPOFF64:
    return R_DTPREL;
  case R_X86_64_PC8:
  case R_X86_64_PC16:
  case R_X86_64_PC32:
  case R_X86_64_PC64:
    return R_PC;
  case R_X86_64_GOTOFF64:
    return R_GOTPLTREL;
  case R_X86_64_GOTPC32:
  case R_X86_64_GOTPC64:
    return R_GOTPLTONLY_PC;
  case R_X86_64_NONE:
    return R_NONE;
  default:
    Err(ctx) << getErrorLoc(ctx, loc) << "unknown relocation (" << type.v
             << ") against symbol " << &s;
    return R_NONE;
  }
}

void X86_64::writeGotPltHeader(uint8_t *buf) const {
  // The first entry holds the link-time address of _DYNAMIC. It is documented
  // in the psABI and glibc before Aug 2021 used the entry to compute run-time
  // load address of the shared object (note that this is relevant for linking
  // ld.so, not any other program).
  write64le(buf, ctx.in.dynamic->getVA());
}

void X86_64::writeGotPlt(uint8_t *buf, const Symbol &s) const {
  // See comments in X86::writeGotPlt.
  write64le(buf, s.getPltVA(ctx) + 6);
}

void X86_64::writeIgotPlt(uint8_t *buf, const Symbol &s) const {
  // An x86 entry is the address of the ifunc resolver function (for -z rel).
  if (ctx.arg.writeAddends)
    write64le(buf, s.getVA(ctx));
}

void X86_64::writePltHeader(uint8_t *buf) const {
  const uint8_t pltData[] = {
      0xff, 0x35, 0, 0, 0, 0, // pushq GOTPLT+8(%rip)
      0xff, 0x25, 0, 0, 0, 0, // jmp *GOTPLT+16(%rip)
      0x0f, 0x1f, 0x40, 0x00, // nop
  };
  memcpy(buf, pltData, sizeof(pltData));
  uint64_t gotPlt = ctx.in.gotPlt->getVA();
  uint64_t plt = ctx.in.ibtPlt ? ctx.in.ibtPlt->getVA() : ctx.in.plt->getVA();
  write32le(buf + 2, gotPlt - plt + 2); // GOTPLT+8
  write32le(buf + 8, gotPlt - plt + 4); // GOTPLT+16
}

void X86_64::writePlt(uint8_t *buf, const Symbol &sym,
                      uint64_t pltEntryAddr) const {
  const uint8_t inst[] = {
      0xff, 0x25, 0, 0, 0, 0, // jmpq *got(%rip)
      0x68, 0, 0, 0, 0,       // pushq <relocation index>
      0xe9, 0, 0, 0, 0,       // jmpq plt[0]
  };
  memcpy(buf, inst, sizeof(inst));

  write32le(buf + 2, sym.getGotPltVA(ctx) - pltEntryAddr - 6);
  write32le(buf + 7, sym.getPltIdx(ctx));
  write32le(buf + 12, ctx.in.plt->getVA() - pltEntryAddr - 16);
}

RelType X86_64::getDynRel(RelType type) const {
  if (type == symbolicRel || type == R_X86_64_SIZE32 || type == R_X86_64_SIZE64)
    return type;
  return R_X86_64_NONE;
}

void X86_64::scanSectionImpl(InputSection &sec, ArrayRef<Elf_Rela> rels,
                             unsigned shard) {
  RelocScan rs(ctx, &sec, shard);
  sec.relocations.reserve(rels.size());

  for (auto it = rels.begin(); it != rels.end(); ++it) {
    const Elf_Rela &rel = *it;
    uint32_t symIdx = rel.getSymbol(false);
    Symbol &sym = sec.file->getSymbol(symIdx);
    uint64_t offset = rel.r_offset;
    RelType type = rel.getType(false);
    if (sym.isUndefined() && symIdx != 0 &&
        rs.maybeReportUndefined(cast<Undefined>(sym), offset))
      continue;
    int64_t addend = rel.r_addend;
    RelExpr expr;
    // Relocation types that only need a RelExpr set `expr` and break out of
    // the switch to reach rs.process(). Types that need special handling
    // (fast-path helpers, TLS) call a handler and use `continue`.
    switch (type) {
    case R_X86_64_NONE:
      continue;

      // Absolute relocations:
    case R_X86_64_8:
    case R_X86_64_16:
    case R_X86_64_32:
    case R_X86_64_32S:
    case R_X86_64_64:
      expr = R_ABS;
      break;

      // PC-relative relocations:
    case R_X86_64_PC8:
    case R_X86_64_PC16:
    case R_X86_64_PC32:
    case R_X86_64_PC64:
      rs.processR_PC(type, offset, addend, sym);
      continue;

      // GOT-generating relocations:
    case R_X86_64_GOTPC32:
    case R_X86_64_GOTPC64:
      ctx.in.gotPlt->hasGotPltOffRel.store(true, std::memory_order_relaxed);
      expr = R_GOTPLTONLY_PC;
      break;
    case R_X86_64_GOTOFF64:
      ctx.in.gotPlt->hasGotPltOffRel.store(true, std::memory_order_relaxed);
      expr = R_GOTPLTREL;
      break;
    case R_X86_64_GOT32:
    case R_X86_64_GOT64:
      ctx.in.gotPlt->hasGotPltOffRel.store(true, std::memory_order_relaxed);
      expr = R_GOTPLT;
      break;
    case R_X86_64_PLTOFF64:
      ctx.in.gotPlt->hasGotPltOffRel.store(true, std::memory_order_relaxed);
      expr = R_PLT_GOTPLT;
      break;
    case R_X86_64_GOTPCREL:
    case R_X86_64_GOTPCRELX:
    case R_X86_64_REX_GOTPCRELX:
    case R_X86_64_CODE_4_GOTPCRELX:
      expr = R_GOT_PC;
      break;

      // PLT-generating relocation:
    case R_X86_64_PLT32:
      rs.processR_PLT_PC(type, offset, addend, sym);
      continue;

      // TLS relocations:
    case R_X86_64_TPOFF32:
    case R_X86_64_TPOFF64:
      if (rs.checkTlsLe(offset, sym, type))
        continue;
      expr = R_TPREL;
      break;
    case R_X86_64_GOTTPOFF:
    case R_X86_64_CODE_4_GOTTPOFF:
    case R_X86_64_CODE_6_GOTTPOFF:
      rs.handleTlsIe(R_GOT_PC, type, offset, addend, sym);
      continue;
    case R_X86_64_TLSGD:
      if (rs.handleTlsGd(R_TLSGD_PC, R_GOT_PC, R_TPREL, type, offset, addend,
                         sym))
        ++it;
      continue;
    case R_X86_64_TLSLD:
      if (rs.handleTlsLd(R_TLSLD_PC, type, offset, addend, sym))
        ++it;
      continue;
    case R_X86_64_DTPOFF32:
    case R_X86_64_DTPOFF64:
      sec.addReloc(
          {ctx.arg.shared ? R_DTPREL : R_TPREL, type, offset, addend, &sym});
      continue;
    case R_X86_64_TLSDESC_CALL:
      // For executables, TLSDESC is optimized to IE or LE. Use R_TPREL as the
      // rewrites for this relocation are identical.
      if (!ctx.arg.shared)
        sec.addReloc({R_TPREL, type, offset, addend, &sym});
      continue;
    case R_X86_64_GOTPC32_TLSDESC:
    case R_X86_64_CODE_4_GOTPC32_TLSDESC:
      rs.handleTlsDesc(R_TLSDESC_PC, R_GOT_PC, type, offset, addend, sym);
      continue;

      // Misc relocations:
    case R_X86_64_DLS_DISP32:
      sec.addReloc({R_DLS_RELAX, type, offset, addend, &sym});
      continue;
    case R_X86_64_SIZE32:
    case R_X86_64_SIZE64:
      expr = R_SIZE;
      break;

    default:
      Err(ctx) << getErrorLoc(ctx, sec.content().data() + offset)
               << "unknown relocation (" << type.v << ") against symbol "
               << &sym;
      continue;
    }
    rs.process(expr, type, offset, sym, addend);
  }

  if (ctx.arg.branchToBranch)
    llvm::stable_sort(sec.relocs(),
                      [](auto &l, auto &r) { return l.offset < r.offset; });
}

static bool isPltOff64Tls(const uint8_t *loc) {
  return loc[4] == 0x48 && loc[5] == 0xb8;
}

void X86_64::relaxTlsGdToLe(uint8_t *loc, const Relocation &rel,
                            uint64_t val) const {
  if (rel.type == R_X86_64_TLSGD) {
    // TLSGD can be directly followed by MOVABS (instead of CALL):
    //   leaq x@tlsgd(%rip), %rdi             # 48 8d 3d <disp32>, TLSGD
    //   movabsq $__tls_get_addr@pltoff, %rax # 48 b8 <imm64>, PLTOFF64
    //   addq %REG, %rax
    //   callq *%rax
    if (isPltOff64Tls(loc)) {
      // Convert to the following three instructions.
      const uint8_t inst[] = {
          0x64, 0x48, 0x8b, 0x04, 0x25, 0x00, 0x00,
          0x00, 0x00,                            // mov %fs:0x0,%rax
          0x48, 0x8d, 0x80, 0,    0,    0,    0, // lea x@tpoff,%rax
          0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00,    // 6-byte nop
      };
      memcpy(loc - 3, inst, sizeof(inst));
      // The original code used a pc relative relocation and so we have to
      // compensate for the -4 in had in the addend.
      write32le(loc + 9, val + 4);
      return;
    }
    // Convert
    //   .byte 0x66
    //   leaq x@tlsgd(%rip), %rdi
    //   .word 0x6666
    //   rex64
    //   call __tls_get_addr@plt
    // to the following two instructions.
    const uint8_t inst[] = {
        0x64, 0x48, 0x8b, 0x04, 0x25, 0x00, 0x00,
        0x00, 0x00,                            // mov %fs:0x0,%rax
        0x48, 0x8d, 0x80, 0,    0,    0,    0, // lea x@tpoff,%rax
    };
    memcpy(loc - 4, inst, sizeof(inst));
    write32le(loc + 8, val + 4);
  } else if (rel.type == R_X86_64_GOTPC32_TLSDESC ||
             rel.type == R_X86_64_CODE_4_GOTPC32_TLSDESC) {
    // Convert leaq x@tlsdesc(%rip), %REG to movq $x@tpoff, %REG.
    if ((loc[-3] & 0xfb) != 0x48 || loc[-2] != 0x8d ||
        (loc[-1] & 0xc7) != 0x05) {
      Err(ctx) << getErrorLoc(ctx, (rel.type == R_X86_64_GOTPC32_TLSDESC)
                                       ? loc - 3
                                       : loc - 4)
               << "R_X86_64_GOTPC32_TLSDESC/R_X86_64_CODE_4_GOTPC32_TLSDESC "
                  "must be used in leaq x@tlsdesc(%rip), %REG";
      return;
    }
    if (rel.type == R_X86_64_GOTPC32_TLSDESC) {
      loc[-3] = 0x48 | ((loc[-3] >> 2) & 1);
    } else {
      loc[-3] = (loc[-3] & ~0x44) | ((loc[-3] & 0x44) >> 2);
    }
    loc[-2] = 0xc7;
    loc[-1] = 0xc0 | ((loc[-1] >> 3) & 7);

    write32le(loc, val + 4);
  } else {
    // Convert call *x@tlsdesc(%REG) to xchg ax, ax.
    assert(rel.type == R_X86_64_TLSDESC_CALL);
    loc[0] = 0x66;
    loc[1] = 0x90;
  }
}

void X86_64::relaxTlsGdToIe(uint8_t *loc, const Relocation &rel,
                            uint64_t val) const {
  if (rel.type == R_X86_64_TLSGD) {
    if (isPltOff64Tls(loc)) {
      // Convert
      //   leaq x@tlsgd(%rip), %rdi             # 48 8d 3d <disp32>, TLSLD
      //   movabsq $__tls_get_addr@pltoff, %rax # 48 b8 <imm64>, PLTOFF64
      //   addq %REG, %rax
      //   callq *%rax
      // to the following three instructions.
      const uint8_t inst[] = {
          0x64, 0x48, 0x8b, 0x04, 0x25, 0x00, 0x00,
          0x00, 0x00,                            // mov %fs:0x0,%rax
          0x48, 0x03, 0x05, 0,    0,    0,    0, // addq x@gottpoff(%rip),%rax
          0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00,    // nopw 0x0(%rax,%rax,1)
      };
      memcpy(loc - 3, inst, sizeof(inst));
      // Both code sequences are PC relatives, but since we are moving the
      // constant forward by 9 bytes we have to subtract the value by 9.
      checkInt(ctx, loc, val - 9, 32, rel);
      write32le(loc + 9, val - 9);
      return;
    }
    // Convert
    //   .byte 0x66
    //   leaq x@tlsgd(%rip), %rdi
    //   .word 0x6666
    //   rex64
    //   call __tls_get_addr@plt
    // to the following two instructions.
    const uint8_t inst[] = {
        0x64, 0x48, 0x8b, 0x04, 0x25, 0x00, 0x00,
        0x00, 0x00,                            // mov %fs:0x0,%rax
        0x48, 0x03, 0x05, 0,    0,    0,    0, // addq x@gottpoff(%rip),%rax
    };
    memcpy(loc - 4, inst, sizeof(inst));

    // Both code sequences are PC relatives, but since we are moving the
    // constant forward by 8 bytes we have to subtract the value by 8.
    checkInt(ctx, loc, val - 8, 32, rel);
    write32le(loc + 8, val - 8);
  } else if (rel.type == R_X86_64_GOTPC32_TLSDESC ||
             rel.type == R_X86_64_CODE_4_GOTPC32_TLSDESC) {
    // Convert leaq x@tlsdesc(%rip), %REG to movq x@gottpoff(%rip), %REG.
    if ((loc[-3] & 0xfb) != 0x48 || loc[-2] != 0x8d ||
        (loc[-1] & 0xc7) != 0x05) {
      Err(ctx) << getErrorLoc(ctx, (rel.type == R_X86_64_GOTPC32_TLSDESC)
                                       ? loc - 3
                                       : loc - 4)
               << "R_X86_64_GOTPC32_TLSDESC/R_X86_64_CODE_4_GOTPC32_TLSDESC "
                  "must be used in leaq x@tlsdesc(%rip), %REG";
      return;
    }
    loc[-2] = 0x8b;
    checkInt(ctx, loc, val, 32, rel);
    write32le(loc, val);
  }
}

// In some conditions,
// R_X86_64_GOTTPOFF/R_X86_64_CODE_4_GOTTPOFF/R_X86_64_CODE_6_GOTTPOFF
// relocation can be optimized to R_X86_64_TPOFF32 so that it does not use GOT.
void X86_64::relaxTlsIeToLe(uint8_t *loc, const Relocation &rel,
                            uint64_t val) const {
  uint8_t *inst = loc - 3;
  uint8_t reg = loc[-1] >> 3;
  uint8_t *regSlot = loc - 1;

  if (rel.type == R_X86_64_GOTTPOFF) {
    // Note that ADD with RSP or R12 is converted to ADD instead of LEA
    // because LEA with these registers needs 4 bytes to encode and thus
    // wouldn't fit the space.

    if (memcmp(inst, "\x48\x03\x25", 3) == 0) {
      // "addq foo@gottpoff(%rip),%rsp" -> "addq $foo,%rsp"
      memcpy(inst, "\x48\x81\xc4", 3);
    } else if (memcmp(inst, "\x4c\x03\x25", 3) == 0) {
      // "addq foo@gottpoff(%rip),%r12" -> "addq $foo,%r12"
      memcpy(inst, "\x49\x81\xc4", 3);
    } else if (memcmp(inst, "\x4c\x03", 2) == 0) {
      // "addq foo@gottpoff(%rip),%r[8-15]" -> "leaq foo(%r[8-15]),%r[8-15]"
      memcpy(inst, "\x4d\x8d", 2);
      *regSlot = 0x80 | (reg << 3) | reg;
    } else if (memcmp(inst, "\x48\x03", 2) == 0) {
      // "addq foo@gottpoff(%rip),%reg -> "leaq foo(%reg),%reg"
      memcpy(inst, "\x48\x8d", 2);
      *regSlot = 0x80 | (reg << 3) | reg;
    } else if (memcmp(inst, "\x4c\x8b", 2) == 0) {
      // "movq foo@gottpoff(%rip),%r[8-15]" -> "movq $foo,%r[8-15]"
      memcpy(inst, "\x49\xc7", 2);
      *regSlot = 0xc0 | reg;
    } else if (memcmp(inst, "\x48\x8b", 2) == 0) {
      // "movq foo@gottpoff(%rip),%reg" -> "movq $foo,%reg"
      memcpy(inst, "\x48\xc7", 2);
      *regSlot = 0xc0 | reg;
    } else {
      Err(ctx)
          << getErrorLoc(ctx, loc - 3)
          << "R_X86_64_GOTTPOFF must be used in MOVQ or ADDQ instructions only";
    }
  } else if (rel.type == R_X86_64_CODE_4_GOTTPOFF) {
    if (loc[-4] != 0xd5) {
      Err(ctx) << getErrorLoc(ctx, loc - 4)
               << "invalid prefix with R_X86_64_CODE_4_GOTTPOFF!";
      return;
    }
    const uint8_t rex = loc[-3];
    loc[-3] = (rex & ~0x44) | (rex & 0x44) >> 2;
    *regSlot = 0xc0 | reg;

    if (loc[-2] == 0x8b) {
      // "movq foo@gottpoff(%rip),%r[16-31]" -> "movq $foo,%r[16-31]"
      loc[-2] = 0xc7;
    } else if (loc[-2] == 0x03) {
      // "addq foo@gottpoff(%rip),%r[16-31]" -> "addq $foo,%r[16-31]"
      loc[-2] = 0x81;
    } else {
      Err(ctx) << getErrorLoc(ctx, loc - 4)
               << "R_X86_64_CODE_4_GOTTPOFF must be used in MOVQ or ADDQ "
                  "instructions only";
    }
  } else if (rel.type == R_X86_64_CODE_6_GOTTPOFF) {
    if (loc[-6] != 0x62) {
      Err(ctx) << getErrorLoc(ctx, loc - 6)
               << "invalid prefix with R_X86_64_CODE_6_GOTTPOFF!";
      return;
    }
    // Check bits are satisfied:
    //   loc[-5]: X==1 (inverted polarity), (loc[-5] & 0x7) == 0x4
    //   loc[-4]: W==1, X2==1 (inverted polarity), pp==0b00(NP)
    //   loc[-3]: NF==1 or ND==1
    //   loc[-2]: opcode==0x1 or opcode==0x3
    //   loc[-1]: Mod==0b00, RM==0b101
    if (((loc[-5] & 0x47) == 0x44) && ((loc[-4] & 0x87) == 0x84) &&
        ((loc[-3] & 0x14) != 0) && (loc[-2] == 0x1 || loc[-2] == 0x3) &&
        ((loc[-1] & 0xc7) == 0x5)) {
      // "addq %reg1, foo@GOTTPOFF(%rip), %reg2" -> "addq $foo, %reg1, %reg2"
      // "addq foo@GOTTPOFF(%rip), %reg1, %reg2" -> "addq $foo, %reg1, %reg2"
      // "{nf} addq %reg1, foo@GOTTPOFF(%rip), %reg2"
      //   -> "{nf} addq $foo, %reg1, %reg2"
      // "{nf} addq name@GOTTPOFF(%rip), %reg1, %reg2"
      //    -> "{nf} addq $foo, %reg1, %reg2"
      // "{nf} addq name@GOTTPOFF(%rip), %reg" -> "{nf} addq $foo, %reg"
      loc[-2] = 0x81;
      // Move R bits to B bits in EVEX payloads and ModRM byte.
      const uint8_t evexPayload0 = loc[-5];
      if ((evexPayload0 & (1 << 7)) == 0)
        loc[-5] = (evexPayload0 | (1 << 7)) & ~(1 << 5);
      if ((evexPayload0 & (1 << 4)) == 0)
        loc[-5] = evexPayload0 | (1 << 4) | (1 << 3);
      *regSlot = 0xc0 | reg;
    } else {
      Err(ctx) << getErrorLoc(ctx, loc - 6)
               << "R_X86_64_CODE_6_GOTTPOFF must be used in ADDQ instructions "
                  "with NDD/NF/NDD+NF only";
    }
  } else {
    llvm_unreachable("Unsupported relocation type!");
  }

  // The original code used a PC relative relocation.
  // Need to compensate for the -4 it had in the addend.
  write32le(loc, val + 4);
}

void X86_64::relaxTlsLdToLe(uint8_t *loc, const Relocation &rel,
                            uint64_t val) const {
  const uint8_t inst[] = {
      0x66, 0x66,                                           // .word 0x6666
      0x66,                                                 // .byte 0x66
      0x64, 0x48, 0x8b, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00, // mov %fs:0,%rax
  };

  if (loc[4] == 0xe8) {
    // Convert
    //   leaq bar@tlsld(%rip), %rdi           # 48 8d 3d <Loc>
    //   callq __tls_get_addr@PLT             # e8 <disp32>
    //   leaq bar@dtpoff(%rax), %rcx
    // to
    //   .word 0x6666
    //   .byte 0x66
    //   mov %fs:0,%rax
    //   leaq bar@tpoff(%rax), %rcx
    memcpy(loc - 3, inst, sizeof(inst));
    return;
  }

  if (loc[4] == 0xff && loc[5] == 0x15) {
    // Convert
    //   leaq  x@tlsld(%rip),%rdi               # 48 8d 3d <Loc>
    //   call *__tls_get_addr@GOTPCREL(%rip)    # ff 15 <disp32>
    // to
    //   .long  0x66666666
    //   movq   %fs:0,%rax
    // See "Table 11.9: LD -> LE Code Transition (LP64)" in
    // https://raw.githubusercontent.com/wiki/hjl-tools/x86-psABI/x86-64-psABI-1.0.pdf
    loc[-3] = 0x66;
    memcpy(loc - 2, inst, sizeof(inst));
    return;
  }

  if (isPltOff64Tls(loc)) {
    // Convert
    //   leaq x@tlsld(%rip), %rdi
    //   movabsq $__tls_get_addr@pltoff, %rax
    //   addq %REG, %rax
    //   callq *%rax
    // to
    //   data16 data16 data16 cs nopw 0x0(%rax,%rax,1)
    //   movq %fs:0,%rax
    const uint8_t inst[] = {
        0x66, 0x66, 0x66, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00,
        0x00, 0x00, 0x00, 0x00,                               // 13-byte nop
        0x64, 0x48, 0x8b, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00, // movq %fs:0,%rax
    };
    memcpy(loc - 3, inst, sizeof(inst));
    return;
  }

  ErrAlways(ctx)
      << getErrorLoc(ctx, loc - 3)
      << "expected R_X86_64_PLT32 or R_X86_64_GOTPCRELX after R_X86_64_TLSLD";
}

// A JumpInstrMod at a specific offset indicates that the jump instruction
// opcode at that offset must be modified.  This is specifically used to relax
// jump instructions with basic block sections.  This function looks at the
// JumpMod and effects the change.
void X86_64::applyJumpInstrMod(uint8_t *loc, JumpModType type,
                               unsigned size) const {
  switch (type) {
  case J_JMP_32:
    if (size == 4)
      *loc = 0xe9;
    else
      *loc = 0xeb;
    break;
  case J_JE_32:
    if (size == 4) {
      loc[-1] = 0x0f;
      *loc = 0x84;
    } else
      *loc = 0x74;
    break;
  case J_JNE_32:
    if (size == 4) {
      loc[-1] = 0x0f;
      *loc = 0x85;
    } else
      *loc = 0x75;
    break;
  case J_JG_32:
    if (size == 4) {
      loc[-1] = 0x0f;
      *loc = 0x8f;
    } else
      *loc = 0x7f;
    break;
  case J_JGE_32:
    if (size == 4) {
      loc[-1] = 0x0f;
      *loc = 0x8d;
    } else
      *loc = 0x7d;
    break;
  case J_JB_32:
    if (size == 4) {
      loc[-1] = 0x0f;
      *loc = 0x82;
    } else
      *loc = 0x72;
    break;
  case J_JBE_32:
    if (size == 4) {
      loc[-1] = 0x0f;
      *loc = 0x86;
    } else
      *loc = 0x76;
    break;
  case J_JL_32:
    if (size == 4) {
      loc[-1] = 0x0f;
      *loc = 0x8c;
    } else
      *loc = 0x7c;
    break;
  case J_JLE_32:
    if (size == 4) {
      loc[-1] = 0x0f;
      *loc = 0x8e;
    } else
      *loc = 0x7e;
    break;
  case J_JA_32:
    if (size == 4) {
      loc[-1] = 0x0f;
      *loc = 0x87;
    } else
      *loc = 0x77;
    break;
  case J_JAE_32:
    if (size == 4) {
      loc[-1] = 0x0f;
      *loc = 0x83;
    } else
      *loc = 0x73;
    break;
  case J_UNKNOWN:
    llvm_unreachable("Unknown Jump Relocation");
  }
}

int64_t X86_64::getImplicitAddend(const uint8_t *buf, RelType type) const {
  switch (type) {
  case R_X86_64_8:
  case R_X86_64_PC8:
    return SignExtend64<8>(*buf);
  case R_X86_64_16:
  case R_X86_64_PC16:
    return SignExtend64<16>(read16le(buf));
  case R_X86_64_32:
  case R_X86_64_32S:
  case R_X86_64_TPOFF32:
  case R_X86_64_GOT32:
  case R_X86_64_GOTPC32:
  case R_X86_64_GOTPC32_TLSDESC:
  case R_X86_64_GOTPCREL:
  case R_X86_64_GOTPCRELX:
  case R_X86_64_REX_GOTPCRELX:
  case R_X86_64_CODE_4_GOTPCRELX:
  case R_X86_64_PC32:
  case R_X86_64_DLS_DISP32:
  case R_X86_64_GOTTPOFF:
  case R_X86_64_CODE_4_GOTTPOFF:
  case R_X86_64_CODE_6_GOTTPOFF:
  case R_X86_64_PLT32:
  case R_X86_64_TLSGD:
  case R_X86_64_TLSLD:
  case R_X86_64_DTPOFF32:
  case R_X86_64_SIZE32:
    return SignExtend64<32>(read32le(buf));
  case R_X86_64_64:
  case R_X86_64_TPOFF64:
  case R_X86_64_DTPOFF64:
  case R_X86_64_DTPMOD64:
  case R_X86_64_PC64:
  case R_X86_64_SIZE64:
  case R_X86_64_GLOB_DAT:
  case R_X86_64_GOT64:
  case R_X86_64_GOTOFF64:
  case R_X86_64_GOTPC64:
  case R_X86_64_PLTOFF64:
  case R_X86_64_IRELATIVE:
  case R_X86_64_RELATIVE:
    return read64le(buf);
  case R_X86_64_DLS_RELATIVE:
    return ctx.arg.is64 ? read64le(buf) : read32le(buf);
  case R_X86_64_TLSDESC:
    return read64le(buf + 8);
  case R_X86_64_JUMP_SLOT:
  case R_X86_64_NONE:
    // These relocations are defined as not having an implicit addend.
    return 0;
  default:
    InternalErr(ctx, buf) << "cannot read addend for relocation " << type;
    return 0;
  }
}

static void relaxGot(uint8_t *loc, const Relocation &rel, uint64_t val);

void X86_64::relocate(uint8_t *loc, const Relocation &rel, uint64_t val) const {
  switch (rel.type) {
  case R_X86_64_8:
    checkIntUInt(ctx, loc, val, 8, rel);
    *loc = val;
    break;
  case R_X86_64_PC8:
    checkInt(ctx, loc, val, 8, rel);
    *loc = val;
    break;
  case R_X86_64_16:
    checkIntUInt(ctx, loc, val, 16, rel);
    write16le(loc, val);
    break;
  case R_X86_64_PC16:
    checkInt(ctx, loc, val, 16, rel);
    write16le(loc, val);
    break;
  case R_X86_64_32:
    checkUInt(ctx, loc, val, 32, rel);
    write32le(loc, val);
    break;
  case R_X86_64_32S:
  case R_X86_64_GOT32:
  case R_X86_64_GOTPC32:
  case R_X86_64_GOTPCREL:
  case R_X86_64_PC32:
  case R_X86_64_PLT32:
  case R_X86_64_DTPOFF32:
  case R_X86_64_SIZE32:
    checkInt(ctx, loc, val, 32, rel);
    write32le(loc, val);
    break;
  case R_X86_64_64:
  case R_X86_64_TPOFF64:
  case R_X86_64_DTPOFF64:
  case R_X86_64_PC64:
  case R_X86_64_SIZE64:
  case R_X86_64_GOT64:
  case R_X86_64_GOTOFF64:
  case R_X86_64_GOTPC64:
  case R_X86_64_PLTOFF64:
    write64le(loc, val);
    break;
  case R_X86_64_GOTPCRELX:
  case R_X86_64_REX_GOTPCRELX:
  case R_X86_64_CODE_4_GOTPCRELX:
    if (rel.expr != R_GOT_PC) {
      relaxGot(loc, rel, val);
    } else {
      checkInt(ctx, loc, val, 32, rel);
      write32le(loc, val);
    }
    break;
  case R_X86_64_GOTPC32_TLSDESC:
  case R_X86_64_CODE_4_GOTPC32_TLSDESC:
  case R_X86_64_TLSDESC_CALL:
  case R_X86_64_TLSGD:
    if (rel.expr == R_TPREL) {
      relaxTlsGdToLe(loc, rel, val);
    } else if (rel.expr == R_GOT_PC) {
      relaxTlsGdToIe(loc, rel, val);
    } else {
      checkInt(ctx, loc, val, 32, rel);
      write32le(loc, val);
    }
    break;
  case R_X86_64_TLSLD:
    if (rel.expr == R_TPREL) {
      relaxTlsLdToLe(loc, rel, val);
    } else {
      checkInt(ctx, loc, val, 32, rel);
      write32le(loc, val);
    }
    break;
  case R_X86_64_GOTTPOFF:
  case R_X86_64_CODE_4_GOTTPOFF:
  case R_X86_64_CODE_6_GOTTPOFF:
    if (rel.expr == R_TPREL) {
      relaxTlsIeToLe(loc, rel, val);
    } else {
      checkInt(ctx, loc, val, 32, rel);
      write32le(loc, val);
    }
    break;
  case R_X86_64_TPOFF32:
    checkInt(ctx, loc, val, 32, rel);
    write32le(loc, val);
    break;

  case R_X86_64_TLSDESC:
    // The addend is stored in the second 64-bit word.
    write64le(loc + 8, val);
    break;
  default:
    llvm_unreachable("unknown relocation");
  }
}

RelExpr X86_64::adjustGotPcExpr(RelType type, int64_t addend,
                                const uint8_t *loc) const {
  // Only R_X86_64_[REX_]|[CODE_4_]GOTPCRELX can be relaxed. GNU as may emit
  // GOTPCRELX with addend != -4. Such an instruction does not load the full GOT
  // entry, so we cannot relax the relocation. E.g. movl x@GOTPCREL+4(%rip),
  // %rax (addend=0) loads the high 32 bits of the GOT entry.
  if (!ctx.arg.relax || addend != -4 ||
      (type != R_X86_64_GOTPCRELX && type != R_X86_64_REX_GOTPCRELX &&
       type != R_X86_64_CODE_4_GOTPCRELX))
    return R_GOT_PC;
  const uint8_t op = loc[-2];
  const uint8_t modRm = loc[-1];

  // FIXME: When PIC is disabled and foo is defined locally in the
  // lower 32 bit address space, memory operand in mov can be converted into
  // immediate operand. Otherwise, mov must be changed to lea. We support only
  // latter relaxation at this moment.
  if (op == 0x8b)
    return R_RELAX_GOT_PC;

  // Relax call and jmp.
  if (op == 0xff && (modRm == 0x15 || modRm == 0x25))
    return R_RELAX_GOT_PC;

  // We don't support test/binop instructions without a REX/REX2 prefix.
  if (type == R_X86_64_GOTPCRELX)
    return R_GOT_PC;

  // Relaxation of test, adc, add, and, cmp, or, sbb, sub, xor.
  // If PIC then no relaxation is available.
  return ctx.arg.isPic ? R_GOT_PC : R_RELAX_GOT_PC_NOPIC;
}

// A subset of relaxations can only be applied for no-PIC. This method
// handles such relaxations. Instructions encoding information was taken from:
// "Intel 64 and IA-32 Architectures Software Developer's Manual V2"
// (http://www.intel.com/content/dam/www/public/us/en/documents/manuals/
//    64-ia-32-architectures-software-developer-instruction-set-reference-manual-325383.pdf)
static void relaxGotNoPic(uint8_t *loc, uint64_t val, uint8_t op, uint8_t modRm,
                          bool isRex2) {
  const uint8_t rex = loc[-3];
  // Convert "test %reg, foo@GOTPCREL(%rip)" to "test $foo, %reg".
  if (op == 0x85) {
    // See "TEST-Logical Compare" (4-428 Vol. 2B),
    // TEST r/m64, r64 uses "full" ModR / M byte (no opcode extension).

    // ModR/M byte has form XX YYY ZZZ, where
    // YYY is MODRM.reg(register 2), ZZZ is MODRM.rm(register 1).
    // XX has different meanings:
    // 00: The operand's memory address is in reg1.
    // 01: The operand's memory address is reg1 + a byte-sized displacement.
    // 10: The operand's memory address is reg1 + a word-sized displacement.
    // 11: The operand is reg1 itself.
    // If an instruction requires only one operand, the unused reg2 field
    // holds extra opcode bits rather than a register code
    // 0xC0 == 11 000 000 binary.
    // 0x38 == 00 111 000 binary.
    // We transfer reg2 to reg1 here as operand.
    // See "2.1.3 ModR/M and SIB Bytes" (Vol. 2A 2-3).
    loc[-1] = 0xc0 | (modRm & 0x38) >> 3; // ModR/M byte.

    // Change opcode from TEST r/m64, r64 to TEST r/m64, imm32
    // See "TEST-Logical Compare" (4-428 Vol. 2B).
    loc[-2] = 0xf7;

    // Move R bit to the B bit in REX/REX2 byte.
    // REX byte is encoded as 0100WRXB, where
    // 0100 is 4bit fixed pattern.
    // REX.W When 1, a 64-bit operand size is used. Otherwise, when 0, the
    //   default operand size is used (which is 32-bit for most but not all
    //   instructions).
    // REX.R This 1-bit value is an extension to the MODRM.reg field.
    // REX.X This 1-bit value is an extension to the SIB.index field.
    // REX.B This 1-bit value is an extension to the MODRM.rm field or the
    // SIB.base field.
    // See "2.2.1.2 More on REX Prefix Fields " (2-8 Vol. 2A).
    //
    // REX2 prefix is encoded as 0xd5|M|R2|X2|B2|WRXB, where
    // 0xd5 is 1byte fixed pattern.
    // REX2's [W,R,X,B] have the same meanings as REX's.
    // REX2.M encodes the map id.
    // R2/X2/B2 provides the fifth and most siginicant bits of the R/X/B
    // register identifiers, each of which can now address all 32 GPRs.
    if (isRex2)
      loc[-3] = (rex & ~0x44) | (rex & 0x44) >> 2;
    else
      loc[-3] = (rex & ~0x4) | (rex & 0x4) >> 2;
    write32le(loc, val);
    return;
  }

  // If we are here then we need to relax the adc, add, and, cmp, or, sbb, sub
  // or xor operations.

  // Convert "binop foo@GOTPCREL(%rip), %reg" to "binop $foo, %reg".
  // Logic is close to one for test instruction above, but we also
  // write opcode extension here, see below for details.
  loc[-1] = 0xc0 | (modRm & 0x38) >> 3 | (op & 0x3c); // ModR/M byte.

  // Primary opcode is 0x81, opcode extension is one of:
  // 000b = ADD, 001b is OR, 010b is ADC, 011b is SBB,
  // 100b is AND, 101b is SUB, 110b is XOR, 111b is CMP.
  // This value was wrote to MODRM.reg in a line above.
  // See "3.2 INSTRUCTIONS (A-M)" (Vol. 2A 3-15),
  // "INSTRUCTION SET REFERENCE, N-Z" (Vol. 2B 4-1) for
  // descriptions about each operation.
  loc[-2] = 0x81;
  if (isRex2)
    loc[-3] = (rex & ~0x44) | (rex & 0x44) >> 2;
  else
    loc[-3] = (rex & ~0x4) | (rex & 0x4) >> 2;
  write32le(loc, val);
}

static void relaxGot(uint8_t *loc, const Relocation &rel, uint64_t val) {
  assert(isInt<32>(val) &&
         "GOTPCRELX should not have been relaxed if it overflows");
  const uint8_t op = loc[-2];
  const uint8_t modRm = loc[-1];

  // Convert "mov foo@GOTPCREL(%rip),%reg" to "lea foo(%rip),%reg".
  if (op == 0x8b) {
    loc[-2] = 0x8d;
    write32le(loc, val);
    return;
  }

  if (op != 0xff) {
    // We are relaxing a rip relative to an absolute, so compensate
    // for the old -4 addend.
    assert(!rel.sym->file->ctx.arg.isPic);
    relaxGotNoPic(loc, val + 4, op, modRm,
                  rel.type == R_X86_64_CODE_4_GOTPCRELX);
    return;
  }

  // Convert call/jmp instructions.
  if (modRm == 0x15) {
    // ABI says we can convert "call *foo@GOTPCREL(%rip)" to "nop; call foo".
    // Instead we convert to "addr32 call foo" where addr32 is an instruction
    // prefix. That makes result expression to be a single instruction.
    loc[-2] = 0x67; // addr32 prefix
    loc[-1] = 0xe8; // call
    write32le(loc, val);
    return;
  }

  // Convert "jmp *foo@GOTPCREL(%rip)" to "jmp foo; nop".
  // jmp doesn't return, so it is fine to use nop here, it is just a stub.
  assert(modRm == 0x25);
  loc[-2] = 0xe9; // jmp
  loc[3] = 0x90;  // nop
  write32le(loc - 1, val + 1);
}

// A split-stack prologue starts by checking the amount of stack remaining
// in one of two ways:
// A) Comparing of the stack pointer to a field in the tcb.
// B) Or a load of a stack pointer offset with an lea to r10 or r11.
bool X86_64::adjustPrologueForCrossSplitStack(uint8_t *loc, uint8_t *end,
                                              uint8_t stOther) const {
  if (!ctx.arg.is64) {
    ErrAlways(ctx) << "target doesn't support split stacks";
    return false;
  }

  if (loc + 8 >= end)
    return false;

  // Replace "cmp %fs:0x70,%rsp" and subsequent branch
  // with "stc, nopl 0x0(%rax,%rax,1)"
  if (memcmp(loc, "\x64\x48\x3b\x24\x25", 5) == 0) {
    memcpy(loc, "\xf9\x0f\x1f\x84\x00\x00\x00\x00", 8);
    return true;
  }

  // Adjust "lea X(%rsp),%rYY" to lea "(X - 0x4000)(%rsp),%rYY" where rYY could
  // be r10 or r11. The lea instruction feeds a subsequent compare which checks
  // if there is X available stack space. Making X larger effectively reserves
  // that much additional space. The stack grows downward so subtract the value.
  if (memcmp(loc, "\x4c\x8d\x94\x24", 4) == 0 ||
      memcmp(loc, "\x4c\x8d\x9c\x24", 4) == 0) {
    // The offset bytes are encoded four bytes after the start of the
    // instruction.
    write32le(loc + 4, read32le(loc + 4) - 0x4000);
    return true;
  }
  return false;
}

void X86_64::relocateAlloc(InputSection &sec, uint8_t *buf) const {
  uint64_t secAddr = sec.getOutputSection()->addr + sec.outSecOff;
  for (const Relocation &rel : sec.relocs()) {
    if (rel.expr == R_NONE) // See deleteFallThruJmpInsn
      continue;
    uint8_t *loc = buf + rel.offset;
    const uint64_t val = sec.getRelocTargetVA(ctx, rel, secAddr + rel.offset);
    relocate(loc, rel, val);
  }
  if (RelaxAux *aux = sec.relaxAux()) {
    applyJumpInstrMod(buf + aux->jumpInstrMod.offset,
                      aux->jumpInstrMod.original, aux->jumpInstrMod.size);
  }
  if (ctx.dlsRelax)
    applyDlsRelaxations(ctx, sec, buf);
}

//===----------------------------------------------------------------------===//
// x86-64 Dynamically Linked Storage (DLS) GOT Relaxation
//
// The compiler pairs each eligible 64-bit RIP-relative GOT load
// (`movq sym@GOTPCREL(%rip), %rPtr`, REX or APX REX2) with a local `.L` marker
// label (e.g., `.Ldls_got_load*`) at the load's start address, and tags
// dependent `[%rPtr + disp32]` memory/LEA operands with `R_X86_64_DLS_DISP32`
// pointing to that marker plus the field byte offset.
//
// Because x86-64 `disp32` is signed 32-bit, `anchorMaxSpan` is `INT32_MAX`
// (2 GiB - 1) and `anchorBias` is 0. Each group is rewritten in one of three
// modes determined by the target-independent `DlsRelax` driver:
//   - UnrelaxedGot: keeps `GOT[target]` (`delta = 0`) and writes each
//     dependent `disp32` with its original addend.
//   - DlsAnchor: redirects the root GOT load to a shared `GOT[anchor_k]` slot
//     with `delta = off(target) - off(anchor_k)`, patches each dependent
//     `disp32` with `addend + delta`, and folds an adjacent zero-delta
//     self-`lea 0(%rPtr), %rPtr` into a 7- or 8-byte NOP.
//   - NonDlsZeroGot: eliminates the GOT slot for non-SHF_DLS (or `-z nodls`)
//     definitions. When every dependent instruction is contiguous after the GOT
//     load, has no SIB byte, does not clobber `%rPtr` mid-chain, and reaches
//     `targetVA + addend` within `int32_t` of `nextIP`, primary folding NOPs
//     the GOT load and rewrites each dependent `[%rPtr + disp32]` in-place to
//     `[%rip + ripDisp]`. Otherwise, the secondary fallback rewrites the root
//     `movq` (`0x8b`) to `leaq target(%rip), %rPtr` (`0x8d`) and patches the
//     dependent `disp32` fields with their original addends (`delta = 0`).
//===----------------------------------------------------------------------===//

namespace {
// Returns true for x86-64 RIP-relative GOT load relocation types that can
// serve as the root of a DLS relaxation group (including APX REX2).
bool isX86GotLoadRelType(RelType type) {
  return type == R_X86_64_GOTPCREL || type == R_X86_64_GOTPCRELX ||
         type == R_X86_64_REX_GOTPCRELX || type == R_X86_64_CODE_4_GOTPCRELX;
}

// Decoded layout of a single dependent instruction parsed strictly forward from
// a known instruction boundary, used to compute `nextIP` (`insnEnd`) and
// validate or rewrite the instruction in place.
struct X86KnownDepInsn {
  uint64_t insnStart = 0;
  uint64_t insnEnd = 0;
  uint64_t rexOff = UINT64_MAX;
  uint8_t rex = 0;
  uint8_t opcode = 0;
  uint8_t modRm = 0;
  bool isTwoByte0F = false;
  bool has66 = false;
  bool hasSib24 = false;
  unsigned immBytes = 0;
};

// Patch parameters for one dependent instruction under primary direct
// RIP-relative folding: the signed 32-bit displacement relative to `nextIP`,
// and the REX byte offset whose `REX.B` bit (bit 0) must be cleared when
// rewriting `[r8..r15 + disp32]` to `[%rip + disp32]` (or `UINT64_MAX`).
struct X86RipFoldDepInfo {
  int64_t ripDisp = 0;
  uint64_t rexClearOff = UINT64_MAX;
};

// Return true and populate `immBytes` when `(isTwoByte0F, opcode, modRm)` is a
// recognized x86-64 ModRM instruction whose trailing immediate size is known.
static bool getX86ModRMImmBytes(bool isTwoByte0F, uint8_t opcode, uint8_t modRm,
                                bool has66, uint8_t rex, unsigned &immBytes) {
  auto imm16Or32 = [&]() -> unsigned {
    return (has66 && !(rex & 0x08u)) ? 2 : 4;
  };
  if (!isTwoByte0F) {
    switch (opcode) {
    case 0x00u:
    case 0x01u:
    case 0x02u:
    case 0x03u:
    case 0x08u:
    case 0x09u:
    case 0x0au:
    case 0x0bu:
    case 0x10u:
    case 0x11u:
    case 0x12u:
    case 0x13u:
    case 0x18u:
    case 0x19u:
    case 0x1au:
    case 0x1bu:
    case 0x20u:
    case 0x21u:
    case 0x22u:
    case 0x23u:
    case 0x28u:
    case 0x29u:
    case 0x2au:
    case 0x2bu:
    case 0x30u:
    case 0x31u:
    case 0x32u:
    case 0x33u:
    case 0x38u:
    case 0x39u:
    case 0x3au:
    case 0x3bu:
    case 0x63u:
    case 0x84u:
    case 0x85u:
    case 0x86u:
    case 0x87u:
    case 0x88u:
    case 0x89u:
    case 0x8au:
    case 0x8bu:
    case 0x8du:
    case 0x8fu:
    case 0xd0u:
    case 0xd1u:
    case 0xd2u:
    case 0xd3u:
    case 0xfeu:
    case 0xffu:
      immBytes = 0;
      return true;
    case 0x6bu:
    case 0x80u:
    case 0x83u:
    case 0xc0u:
    case 0xc1u:
      immBytes = 1;
      return true;
    case 0xc6u:
      if ((modRm & 0x38u) != 0)
        return false;
      immBytes = 1;
      return true;
    case 0x69u:
    case 0x81u:
      immBytes = imm16Or32();
      return true;
    case 0xc7u:
      if ((modRm & 0x38u) != 0)
        return false;
      immBytes = imm16Or32();
      return true;
    case 0xf6u:
      immBytes = ((modRm & 0x38u) <= 0x08u) ? 1 : 0;
      return true;
    case 0xf7u:
      immBytes = ((modRm & 0x38u) <= 0x08u) ? imm16Or32() : 0;
      return true;
    default:
      return false;
    }
  }
  switch (opcode) {
  case 0x10u:
  case 0x11u:
  case 0x28u:
  case 0x29u:
  case 0x40u:
  case 0x41u:
  case 0x42u:
  case 0x43u:
  case 0x44u:
  case 0x45u:
  case 0x46u:
  case 0x47u:
  case 0x48u:
  case 0x49u:
  case 0x4au:
  case 0x4bu:
  case 0x4cu:
  case 0x4du:
  case 0x4eu:
  case 0x4fu:
  case 0x6fu:
  case 0x7eu:
  case 0x7fu:
  case 0x90u:
  case 0x91u:
  case 0x92u:
  case 0x93u:
  case 0x94u:
  case 0x95u:
  case 0x96u:
  case 0x97u:
  case 0x98u:
  case 0x99u:
  case 0x9au:
  case 0x9bu:
  case 0x9cu:
  case 0x9du:
  case 0x9eu:
  case 0x9fu:
  case 0xa3u:
  case 0xabu:
  case 0xafu:
  case 0xb3u:
  case 0xb6u:
  case 0xb7u:
  case 0xbbu:
  case 0xbcu:
  case 0xbdu:
  case 0xbeu:
  case 0xbfu:
  case 0xc0u:
  case 0xc1u:
  case 0xd6u:
    immBytes = 0;
    return true;
  case 0xbau:
    immBytes = 1;
    return true;
  default:
    return false;
  }
}

// Forward-validate contiguous dependent instructions starting immediately after
// the GOT load. When decoding from `knownStart` lands on `expectedDispOff`
// with a valid ModRM instruction, diagnose non-`[base + disp32]` forms, base
// register mismatches against `rPtr`, and SIB forms using `rPtr` as the index
// register (while keeping valid indexed `[rPtr + idx*scale + disp32]` forms
// where `idx != rPtr` eligible for anchor sharing and secondary `lea`).
static void validateX86ContiguousDeps(Ctx &ctx, DlsGroupTree &tree,
                                      ArrayRef<uint8_t> data,
                                      ArrayRef<Relocation> relocs) {
  if (!tree.valid)
    return;
  const DlsLoadNode &load = tree.loads[0];
  if (load.rPtr >= 16)
    return;
  uint64_t knownStart = load.labelOff + load.loadInsnLen;
  for (const DlsDepUse &dep : load.deps) {
    uint64_t expectedDispOff = relocs[dep.relocIdx].offset;
    if (expectedDispOff < knownStart)
      continue;
    if (expectedDispOff == knownStart || expectedDispOff + 4 > data.size())
      break;
    uint64_t pos = knownStart;
    bool has66 = false;
    for (unsigned pfxCount = 0; pfxCount < 4 && pos < expectedDispOff;
         ++pfxCount) {
      uint8_t b = data[pos];
      if (b == 0x66u) {
        has66 = true;
        ++pos;
      } else if (b == 0xf0u || b == 0xf2u || b == 0xf3u) {
        ++pos;
      } else {
        break;
      }
    }
    uint8_t rex = 0;
    if (pos < expectedDispOff && (data[pos] & 0xf0u) == 0x40u)
      rex = data[pos++];
    if (pos >= expectedDispOff)
      break;
    bool isTwoByte0F = false;
    uint8_t opcode = 0;
    if (data[pos] == 0x0fu) {
      if (pos + 1 >= expectedDispOff)
        break;
      isTwoByte0F = true;
      opcode = data[pos + 1];
      pos += 2;
    } else {
      opcode = data[pos++];
    }
    if (pos >= expectedDispOff)
      break;
    uint8_t modRm = data[pos++];
    unsigned immBytes = 0;
    if (!getX86ModRMImmBytes(isTwoByte0F, opcode, modRm, has66, rex, immBytes))
      break;
    uint8_t mod = (modRm >> 6) & 3u;
    uint8_t rm = modRm & 7u;
    if (mod == 3u)
      break;
    bool hasSib = false;
    uint8_t sib = 0;
    if (rm == 4u) {
      if (pos >= expectedDispOff)
        break;
      sib = data[pos++];
      hasSib = true;
    }
    if (pos != expectedDispOff)
      break;

    if (mod != 2u) {
      Err(ctx) << tree.sec->getLocation(expectedDispOff)
               << ": R_X86_64_DLS_DISP32 requires a [base + disp32] memory "
                  "operand";
      tree.valid = false;
      break;
    }
    uint8_t baseReg = (hasSib ? (sib & 7u) : rm) | ((rex & 0x01u) ? 8u : 0u);
    if (baseReg != load.rPtr) {
      Err(ctx) << tree.sec->getLocation(expectedDispOff)
               << ": R_X86_64_DLS_DISP32 base register does not match GOT "
                  "load destination";
      tree.valid = false;
      break;
    }
    if (hasSib) {
      uint8_t indexReg = ((sib >> 3) & 7u) | ((rex & 0x02u) ? 8u : 0u);
      // SIB.index == 4 with REX.X == 0 encodes no index register.
      if (indexReg != 4u && indexReg == load.rPtr) {
        Err(ctx) << tree.sec->getLocation(expectedDispOff)
                 << ": R_X86_64_DLS_DISP32 cannot use the GOT load "
                    "destination as a SIB index register";
        tree.valid = false;
        break;
      }
    }
    if (expectedDispOff + 4 + immBytes > data.size())
      break;
    knownStart = expectedDispOff + 4 + immBytes;
  }
}

// Decode an x86-64 dependent instruction strictly forward from a known
// instruction start boundary `insnStart`, verifying that its 32-bit memory
// displacement field begins at `expectedDispOff` and uses `rPtr` as base.
// Never inspects bytes prior to `insnStart` because backwards decoding is
// ambiguous on variable-length x86-64 encodings.
bool decodeX86KnownDepInsn(ArrayRef<uint8_t> data, uint64_t insnStart,
                           uint64_t expectedDispOff, uint8_t rPtr,
                           X86KnownDepInsn &out) {
  if (rPtr >= 16 || insnStart >= expectedDispOff ||
      expectedDispOff + 4 > data.size())
    return false;

  out = {};
  out.insnStart = insnStart;
  uint64_t pos = insnStart;

  // Consume at most 4 legacy operand-size / repeat prefixes {0x66, 0xf2, 0xf3}
  // (which also serve as mandatory prefixes for SSE/SSE2 instructions).
  // Segment overrides (0x26/0x2e/0x36/0x3e/0x64/0x65), address-size override
  // (0x67), LOCK (0xf0), and VEX/EVEX/REX2 prefixes are intentionally declined
  // so they never fold to `(%rip)`.
  for (unsigned pfxCount = 0; pfxCount < 4 && pos < expectedDispOff;
       ++pfxCount) {
    uint8_t b = data[pos];
    if (b == 0x66u) {
      out.has66 = true;
      ++pos;
    } else if (b == 0xf2u || b == 0xf3u) {
      ++pos;
    } else {
      break;
    }
  }

  // Optional REX prefix (0x40..0x4f): bit 3 = W (64-bit operand size),
  // bit 2 = R (ModRM.reg[3]), bit 1 = X (SIB.index[3]), bit 0 = B (rm/base[3]).
  if (pos < expectedDispOff && (data[pos] & 0xf0u) == 0x40u) {
    out.rexOff = pos;
    out.rex = data[pos++];
  }
  // Reject REX.X != 0, which selects an extended scaled index register.
  if (out.rex & 0x02u)
    return false;

  // Opcode: 1-byte map or 2-byte `0x0f` escape map.
  if (pos >= expectedDispOff)
    return false;
  if (data[pos] == 0x0fu) {
    if (pos + 1 >= expectedDispOff)
      return false;
    out.isTwoByte0F = true;
    out.opcode = data[pos + 1];
    pos += 2;
  } else {
    out.opcode = data[pos++];
  }

  // ModRM byte (`[mod:2 | reg:3 | rm:3]`): require `mod == 2` (`0x80`), which
  // selects `[base + disp32]` addressing.
  if (pos >= expectedDispOff)
    return false;
  out.modRm = data[pos++];
  if ((out.modRm & 0xc0u) != 0x80u)
    return false;

  // `rm == 4` introduces a SIB byte (`[scale:2 | index:3 | base:3]`). Only
  // `0x24` (`scale=0, index=4 [none], base=4 [rsp/r12]`) is accepted; any
  // indexed form is rejected. Note that `canFoldPrimary` separately rejects
  // `hasSib24` because dropping the SIB byte would shrink the instruction,
  // while `applyGotOrAnchorGroup` allows it to NOP-fold 8-byte self-`lea`s.
  if ((out.modRm & 7u) == 4u) {
    if (pos >= expectedDispOff || data[pos] != 0x24u)
      return false;
    out.hasSib24 = true;
    ++pos;
  }

  // Forward cursor must land on `expectedDispOff` exactly; if any intervening
  // instruction or unconsumed prefix preceded `expectedDispOff`, `pos` will
  // not match.
  if (pos != expectedDispOff)
    return false;

  // Reconstruct the 4-bit base register from `ModRM.rm` and `REX.B`.
  uint8_t baseReg = (out.modRm & 7u) | ((out.rex & 0x01u) ? 8u : 0u);
  if (baseReg != rPtr)
    return false;

  // Classify the opcode to validate register usage and determine the trailing
  // immediate size (`immBytes`). Knowing `immBytes` is mandatory both to
  // compute `insnEnd` (`nextIP` for `S + A - nextIP` RIP-relative folding) and
  // to advance `knownStart` cleanly to the next adjacent instruction.
  uint8_t regField = ((out.modRm >> 3) & 7u) | ((out.rex & 0x04u) ? 8u : 0u);
  if (!out.isTwoByte0F) {
    switch (out.opcode) {
    case 0x8au: // movb m8, r8
    case 0x8bu: // mov m, r
    case 0x8du: // lea m, r
    case 0x63u: // movsxd m32, r64
      out.immBytes = 0;
      break;
    case 0x88u: // movb r8, m8
      // Reject stores whose source register aliases `rPtr`, because primary
      // RIP-folding NOPs the GOT load. Without a REX prefix, `regField` 4..7
      // encode high-byte registers AH/CH/DH/BH aliasing RAX/RCX/RDX/RBX.
      if (regField == rPtr ||
          (!out.rex && regField >= 4 && (regField & 3u) == rPtr))
        return false;
      out.immBytes = 0;
      break;
    case 0x89u: // mov r, m
      // Reject storing `rPtr` itself for the same reason as `0x88` above.
      if (regField == rPtr)
        return false;
      out.immBytes = 0;
      break;
    case 0xc6u: // movb $imm8, m8 (/0)
      if ((out.modRm & 0x38u) != 0)
        return false;
      out.immBytes = 1;
      break;
    case 0xc7u: // movw/l/q $imm16/32, m (/0)
      if ((out.modRm & 0x38u) != 0)
        return false;
      // `0x66` selects a 16-bit immediate unless `REX.W` (bit 3) overrides it
      // to 64-bit operand size with a sign-extended 32-bit immediate.
      out.immBytes = (out.has66 && !(out.rex & 0x08u)) ? 2 : 4;
      break;
    case 0x80u: // ALU m8, imm8
    case 0x83u: // ALU m, imm8
      out.immBytes = 1;
      break;
    case 0x81u: // ALU m, imm16/32
      // Same `0x66` vs. `REX.W` immediate-width rule as `0xc7`.
      out.immBytes = (out.has66 && !(out.rex & 0x08u)) ? 2 : 4;
      break;
    default:
      return false;
    }
  } else {
    switch (out.opcode) {
    case 0xb6u: // movzbl
    case 0xb7u: // movzwl
    case 0xbeu: // movsbl
    case 0xbfu: // movswl
    case 0x10u: // movups/movss/movupd/movsd load (XMM dst)
    case 0x11u: // movups/movss/movupd/movsd store (XMM src, never GPR rPtr)
    case 0x28u: // movaps/movapd load (XMM dst)
    case 0x29u: // movaps/movapd store (XMM src, never GPR rPtr)
    case 0x6fu: // movdqa/movdqu load (XMM dst)
    case 0x7fu: // movdqa/movdqu store (XMM src, never GPR rPtr)
    case 0x7eu: // movd/movq load or store (XMM reg, never GPR rPtr)
    case 0xd6u: // movq store (XMM src, never GPR rPtr)
      out.immBytes = 0;
      break;
    default:
      return false;
    }
  }

  if (expectedDispOff + 4 + out.immBytes > data.size())
    return false;
  out.insnEnd = expectedDispOff + 4 + out.immBytes;
  return true;
}

class X86_64DlsRelaxHooks final : public DlsRelaxHooks {
public:
  // Signed 32-bit `disp32` gives a maximum positive anchor span of INT32_MAX
  // (2 GiB - 1) with zero anchor bias (`anchorBias = 0`).
  X86_64DlsRelaxHooks() { anchorMaxSpan = uint64_t(INT32_MAX); }

  // Discover all DLS relaxation groups in `sec` by scanning
  // `R_X86_64_DLS_DISP32` (`R_DLS_RELAX`) relocations, validating each
  // referenced local marker symbol's root 64-bit GOT load instruction, and
  // binding dependent uses in ascending offset order.
  void buildSectionGroups(Ctx &ctx, InputSection &sec, size_t secIdx,
                          DlsRelaxState &state) const override {
    MutableArrayRef<Relocation> relocs = sec.relocs();
    ArrayRef<uint8_t> data = sec.content();

    // Map relocation offsets of all x86-64 GOT-load relocations in `sec` so we
    // can match each marker symbol to its root GOT load in O(1).
    DenseMap<uint64_t, size_t> gotRelAtOff;
    for (size_t i = 0, e = relocs.size(); i != e; ++i)
      if (isX86GotLoadRelType(relocs[i].type))
        gotRelAtOff.try_emplace(relocs[i].offset, i);

    // Maps marker section offset -> index in `state.trees`, or `UINT32_MAX` if
    // the root instruction at that marker already failed validation (preventing
    // duplicate diagnostics for subsequent dependents of the same marker).
    DenseMap<uint64_t, uint32_t> treeAtLabel;
    for (size_t i = 0, e = relocs.size(); i != e; ++i) {
      Relocation &dep = relocs[i];
      if (dep.expr != R_DLS_RELAX)
        continue;
      // Mark as `R_NONE` so generic `relocateAlloc` leaves patching to
      // `applyDlsRelaxations`.
      dep.expr = R_NONE;

      if (!ctx.arg.is64) {
        Err(ctx) << sec.getLocation(dep.offset)
                 << ": R_X86_64_DLS_DISP32 is not supported in ILP32";
        continue;
      }
      if (dep.offset + 4 > data.size()) {
        Err(ctx) << sec.getLocation(dep.offset)
                 << ": R_X86_64_DLS_DISP32 offset is out of bounds";
        continue;
      }
      auto *marker = dyn_cast_or_null<Defined>(dep.sym);
      if (!marker || !marker->isLocal() || marker->isSection() ||
          marker->section != &sec) {
        Err(ctx) << sec.getLocation(dep.offset)
                 << ": R_X86_64_DLS_DISP32 must reference a local marker "
                    "symbol in the same section";
        continue;
      }
      if (!isInt<32>(dep.addend)) {
        Err(ctx) << sec.getLocation(dep.offset)
                 << ": R_X86_64_DLS_DISP32 addend out of range: " << dep.addend;
        if (auto tIt = treeAtLabel.find(marker->value);
            tIt != treeAtLabel.end() && tIt->second != UINT32_MAX)
          state.trees[tIt->second].valid = false;
        continue;
      }

      uint64_t labelOff = marker->value;
      auto [it, inserted] = treeAtLabel.try_emplace(labelOff, 0);
      if (inserted) {
        // Allow optional legacy alignment padding prefixes (0x2e CS, 0x3e DS,
        // 0x66 operand-size, e.g. from -mbranches-within-32B-boundaries) before
        // the GOT load, degrading padded roots gracefully to unrelaxed GOT
        // accesses so padding bytes and instruction boundaries stay intact.
        uint64_t pfxSkip = 0;
        while (labelOff + pfxSkip < data.size() && pfxSkip < 8 &&
               (data[labelOff + pfxSkip] == 0x2eu ||
                data[labelOff + pfxSkip] == 0x3eu ||
                data[labelOff + pfxSkip] == 0x66u))
          ++pfxSkip;
        uint64_t coreOff = labelOff + pfxSkip;

        // Validate and decode the root 64-bit RIP-relative GOT load:
        //   - Legacy REX (7 bytes): `48|4c 8b ModRM disp32`, where
        //     `(rex & 0xfb) == 0x48` checks REX.W=1, X=0, B=0 (allowing R) and
        //     `(modRm & 0xc7) == 0x05` checks `mod=0, rm=5` (`[%rip+disp32]`).
        //   - APX REX2 (8 bytes): `d5 payload 8b ModRM disp32`, where
        //     `(rex2 & 0xbb) == 0x08` checks M0=0, W=1, X4=B4=X3=B3=0 while
        //     allowing R4 (bit 6) and R3 (bit 2) to address r0..r31.
        uint8_t insnLen = 0;
        uint8_t rPtr = 0;
        uint64_t relOff = 0;
        if (coreOff + 7 <= data.size() && (data[coreOff] & 0xfbu) == 0x48u &&
            data[coreOff + 1] == 0x8bu &&
            (data[coreOff + 2] & 0xc7u) == 0x05u &&
            gotRelAtOff.contains(coreOff + 3)) {
          insnLen = static_cast<uint8_t>(pfxSkip + 7);
          uint8_t rex = data[coreOff];
          uint8_t modRm = data[coreOff + 2];
          rPtr = ((modRm >> 3) & 7u) | ((rex & 0x04u) ? 8u : 0u);
          relOff = coreOff + 3;
        } else if (coreOff + 8 <= data.size() && data[coreOff] == 0xd5u &&
                   (data[coreOff + 1] & 0xbbu) == 0x08u &&
                   data[coreOff + 2] == 0x8bu &&
                   (data[coreOff + 3] & 0xc7u) == 0x05u &&
                   gotRelAtOff.contains(coreOff + 4)) {
          insnLen = static_cast<uint8_t>(pfxSkip + 8);
          uint8_t rex2 = data[coreOff + 1];
          uint8_t modRm = data[coreOff + 3];
          rPtr = ((modRm >> 3) & 7u) | ((rex2 & 0x04u) ? 8u : 0u) |
                 ((rex2 & 0x40u) ? 16u : 0u);
          relOff = coreOff + 4;
        } else {
          Err(ctx) << sec.getLocation(dep.offset)
                   << ": R_X86_64_DLS_DISP32 target '" << marker
                   << "' is not a valid 64-bit GOT load instruction";
          it->second = UINT32_MAX;
          continue;
        }

        size_t gotIdx = gotRelAtOff.lookup(relOff);
        const Relocation &gotRel = relocs[gotIdx];
        uint32_t treeIdx = state.trees.size();
        it->second = treeIdx;

        DlsGroupTree tree;
        tree.sec = &sec;
        tree.secOrderIdx = secIdx;
        tree.rootRelocIdx = gotIdx;
        tree.origRootExpr = gotRel.expr;
        tree.target = gotRel.sym;
        // Compensate for the standard x86-64 PC-relative `-4` relocation bias
        // so `gotAddend == 0` identifies an unoffset GOT slot lookup.
        tree.gotAddend = gotRel.addend + 4;
        tree.gotSym = gotRel.sym;
        if (pfxSkip != 0)
          tree.eligible = false;

        DlsLoadNode load;
        load.labelOff = labelOff;
        load.loadRelocIdx = gotIdx;
        load.origLoadExpr = gotRel.expr;
        load.loadInsnLen = insnLen;
        load.rPtr = rPtr;
        tree.loads.push_back(std::move(load));

        state.trees.push_back(std::move(tree));
        state.secTrees[&sec].push_back(treeIdx);
      }

      if (it->second == UINT32_MAX)
        continue;
      DlsGroupTree &tree = state.trees[it->second];
      tree.loads[0].deps.push_back({i, dep.type, dep.addend, 0});
    }

    // Sort each group's dependent uses by ascending relocation offset so
    // forward sequential instruction decoding in contiguous validation,
    // `canFoldPrimary`, and `applyGotOrAnchorGroup` visits instructions in
    // strict address order.
    if (auto secIt = state.secTrees.find(&sec); secIt != state.secTrees.end()) {
      for (uint32_t treeIdx : secIt->second) {
        DlsGroupTree &tree = state.trees[treeIdx];
        llvm::sort(
            tree.loads[0].deps, [&](const DlsDepUse &a, const DlsDepUse &b) {
              return relocs[a.relocIdx].offset < relocs[b.relocIdx].offset;
            });
        validateX86ContiguousDeps(ctx, tree, data, relocs);
      }
    }
  }

  // Pre-layout check for non-DLS folding: every dependent addend must fit in
  // signed 32-bit `disp32` so the secondary `lea` fallback (`delta = 0`) is
  // representable once `targetVA` is within RIP-relative range.
  bool canStaticallyFoldNonDls(const DlsGroupTree &tree) const override {
    for (const DlsLoadNode &load : tree.loads)
      for (const DlsDepUse &dep : load.deps)
        if (!isInt<32>(dep.addend))
          return false;
    return true;
  }

  // Check whether `dep.addend + delta` fits in a signed 32-bit `disp32`
  // without signed 64-bit overflow.
  bool canDepUseDlsDelta(const DlsDepUse &dep, int64_t delta) const override {
    int64_t finalOff = 0;
    if (llvm::AddOverflow(dep.addend, delta, finalOff))
      return false;
    return isInt<32>(finalOff);
  }

  // Check whether `tree` can use primary direct RIP-relative folding: NOP the
  // root GOT load and rewrite each dependent `[%rPtr + disp32]` instruction
  // in-place to `[%rip + ripDisp]`. When `x86Out` is non-null, populates the
  // per-dependent RIP displacements and optional REX.B clear offsets.
  bool
  canFoldPrimary(const DlsGroupTree &tree, uint64_t secAddr, uint64_t targetVA,
                 SmallVectorImpl<X86RipFoldDepInfo> *x86Out = nullptr) const {
    ArrayRef<uint8_t> data = tree.sec->content();
    ArrayRef<Relocation> relocs = tree.sec->relocs();
    const DlsLoadNode &load = tree.loads[0];
    // APX registers r16..r31 require REX2/EVEX and are not handled by the
    // legacy/REX in-place ModRM rewriter.
    if (load.deps.empty() || load.rPtr >= 16)
      return false;
    uint64_t knownStart = load.labelOff + load.loadInsnLen;
    for (size_t idx = 0, e = load.deps.size(); idx != e; ++idx) {
      const DlsDepUse &dep = load.deps[idx];
      const Relocation &depRel = relocs[dep.relocIdx];
      X86KnownDepInsn dec;
      // Reject non-contiguous instructions and SIB-encoded operands (e.g. r12
      // base with `0x24`), since `[%rip + disp32]` uses no SIB byte and
      // removing it would change instruction length.
      if (!decodeX86KnownDepInsn(data, knownStart, depRel.offset, load.rPtr,
                                 dec) ||
          dec.hasSib24)
        return false;
      // If more dependent uses follow, ensure this instruction does not
      // overwrite `rPtr` (including unprefixed 8-bit `0x8a` writes to
      // AH/CH/DH/BH aliasing RAX/RCX/RDX/RBX), which would invalidate the
      // chain assumption for subsequent uses.
      if (idx + 1 < e) {
        bool writesGpr =
            (!dec.isTwoByte0F &&
             (dec.opcode == 0x8au || dec.opcode == 0x8bu ||
              dec.opcode == 0x8du || dec.opcode == 0x63u)) ||
            (dec.isTwoByte0F && (dec.opcode == 0xb6u || dec.opcode == 0xb7u ||
                                 dec.opcode == 0xbeu || dec.opcode == 0xbfu));
        if (writesGpr) {
          uint8_t rd = ((dec.modRm >> 3) & 7u) | ((dec.rex & 0x04u) ? 8u : 0u);
          if (rd == load.rPtr || (!dec.rex && dec.opcode == 0x8au && rd >= 4 &&
                                  (rd & 3u) == load.rPtr))
            return false;
        }
      }
      // RIP-relative displacement is computed relative to `nextIP` (`insnEnd`,
      // immediately after any trailing immediate bytes).
      uint64_t targetAddr = targetVA + static_cast<uint64_t>(dep.addend);
      uint64_t nextIP = secAddr + dec.insnEnd;
      int64_t ripDisp = static_cast<int64_t>(targetAddr - nextIP);
      if (!isInt<32>(ripDisp))
        return false;
      if (x86Out)
        x86Out->push_back(
            {ripDisp, (dec.rex & 0x01u) ? dec.rexOff : UINT64_MAX});
      knownStart = dec.insnEnd;
    }
    return true;
  }

  // Check whether `tree` can use the secondary `lea target(%rip), %rPtr`
  // fallback: `targetVA` must be within signed 32-bit range of the end of the
  // root GOT load (`gotRelOff + 4`, since `movq`/`leaq` have no immediate),
  // and every dependent use must accept `delta = 0`.
  bool canFoldSecondary(const DlsGroupTree &tree, uint64_t secAddr,
                        uint64_t targetVA) const {
    uint64_t gotRelOff = tree.sec->relocs()[tree.rootRelocIdx].offset;
    uint64_t nextIP = secAddr + gotRelOff + 4;
    int64_t leaDisp = static_cast<int64_t>(targetVA - nextIP);
    if (!isInt<32>(leaDisp))
      return false;
    return canTreeUseDlsDelta(*this, tree, 0);
  }

  // A non-DLS group can avoid allocating a GOT slot if either primary direct
  // RIP-relative folding or the secondary `lea` fallback is in range.
  bool canFoldNonDlsGroup(Ctx &ctx, const DlsGroupTree &tree, uint64_t secAddr,
                          uint64_t targetVA) const override {
    return canFoldPrimary(tree, secAddr, targetVA) ||
           canFoldSecondary(tree, secAddr, targetVA);
  }

  // Patch dependent `R_X86_64_DLS_DISP32` displacements with `addend + delta`
  // for `UnrelaxedGot` (`delta = 0`), `DlsAnchor`, and `NonDlsZeroGot`
  // secondary `lea` fallback groups. When relaxation is active (`DlsAnchor` or
  // `NonDlsZeroGot`), also folds an adjacent zero-delta self-`lea 0(%rPtr),
  // %rPtr` (emitted for escaping pointers) into a canonical 7- or 8-byte NOP.
  void applyGotOrAnchorGroup(Ctx &ctx, const DlsGroupTree &tree,
                             uint8_t *buf) const override {
    ArrayRef<Relocation> relocs = tree.sec->relocs();
    ArrayRef<uint8_t> origData = tree.sec->content();
    for (const DlsLoadNode &load : tree.loads) {
      uint64_t knownStart = load.labelOff + load.loadInsnLen;
      bool haveKnownStart = (tree.mode != DlsGroupMode::UnrelaxedGot &&
                             ctx.arg.relax && ctx.arg.zDlsRelax);
      for (const DlsDepUse &dep : load.deps) {
        const Relocation &depRel = relocs[dep.relocIdx];
        uint64_t depOff = depRel.offset;
        uint8_t *loc = buf + depOff;
        int64_t imm = 0;
        if (llvm::AddOverflow(dep.addend, tree.delta, imm) || !isInt<32>(imm)) {
          Err(ctx) << tree.sec->getLocation(depOff)
                   << ": relocation R_X86_64_DLS_DISP32 out of range: " << imm;
          haveKnownStart = false;
          continue;
        }
        X86KnownDepInsn dec;
        bool decoded =
            haveKnownStart &&
            decodeX86KnownDepInsn(origData, knownStart, depOff, load.rPtr, dec);
        if (decoded)
          knownStart = dec.insnEnd;
        else
          haveKnownStart = false;

        // Fold `leaq 0(%rPtr), %rPtr` (64-bit REX with W=1, X=0, allowing R/B
        // via `(rex & 0xfa) == 0x48`, opcode `0x8d`, `rd == rPtr`) to a
        // matching-length multi-byte NOP (7 bytes without SIB, 8 bytes with
        // `SIB=0x24` for `r12`).
        if (decoded && imm == 0 && !dec.isTwoByte0F && !dec.has66 &&
            (dec.rex & 0xfau) == 0x48u && dec.opcode == 0x8du) {
          uint8_t rd = ((dec.modRm >> 3) & 7u) | ((dec.rex & 0x04u) ? 8u : 0u);
          if (rd == load.rPtr) {
            if (!dec.hasSib24 && dec.insnEnd - dec.insnStart == 7) {
              memcpy(buf + dec.insnStart, "\x0f\x1f\x80\x00\x00\x00\x00", 7);
              continue;
            }
            if (dec.hasSib24 && dec.insnEnd - dec.insnStart == 8) {
              memcpy(buf + dec.insnStart, "\x0f\x1f\x84\x00\x00\x00\x00\x00",
                     8);
              continue;
            }
          }
        }
        write32le(loc, imm);
      }
    }
  }

  // Rewrite a `NonDlsZeroGot` group in place: either apply primary direct
  // RIP-relative folding (NOP-ing the GOT load and rewriting dependent
  // ModRM/REX.B/disp32 fields), or fall back to rewriting the root `movq` into
  // `leaq target(%rip), %rPtr` and patching dependent disp32s with `delta = 0`.
  void applyNonDlsZeroGotGroup(Ctx &ctx, const DlsGroupTree &tree,
                               uint64_t secAddr, uint8_t *buf) const override {
    ArrayRef<Relocation> relocs = tree.sec->relocs();
    uint64_t targetVA = tree.target->getVA(ctx, 0);
    SmallVector<X86RipFoldDepInfo, 4> x86RipInfos;
    bool usePrimary = canFoldPrimary(tree, secAddr, targetVA, &x86RipInfos);
    if (!usePrimary && !canFoldSecondary(tree, secAddr, targetVA)) {
      Err(ctx) << tree.sec->getLocation(relocs[tree.rootRelocIdx].offset)
               << ": DLS non-DLS PC-relative relaxation out of range for '"
               << tree.target << "'; link with -z nodls-relax";
      return;
    }
    const DlsLoadNode &load = tree.loads[0];
    uint64_t gotRelOff = relocs[tree.rootRelocIdx].offset;
    uint64_t labelOff = load.labelOff;
    if (usePrimary) {
      // Replace the 7-byte (REX) or 8-byte (REX2) root `movq` with a
      // matching-length canonical multi-byte NOP.
      if (load.loadInsnLen == 7)
        memcpy(buf + labelOff, "\x0f\x1f\x80\x00\x00\x00\x00", 7);
      else
        memcpy(buf + labelOff, "\x0f\x1f\x84\x00\x00\x00\x00\x00", 8);

      // Rewrite each dependent `[%rPtr + disp32]` to `[%rip + ripDisp]`:
      // keep `ModRM.reg` (`& 0x38`), set `mod=0, rm=5` (`| 0x05`), clear
      // `REX.B` (bit 0) if the original base was r8..r15, and write `ripDisp`.
      for (size_t idx = 0; idx != load.deps.size(); ++idx) {
        uint64_t depOff = relocs[load.deps[idx].relocIdx].offset;
        const X86RipFoldDepInfo &info = x86RipInfos[idx];
        buf[depOff - 1] = (buf[depOff - 1] & 0x38u) | 0x05u;
        if (info.rexClearOff != UINT64_MAX)
          buf[info.rexClearOff] &= ~uint8_t(0x01u);
        write32le(buf + depOff, info.ripDisp);
      }
    } else {
      // Secondary fallback: rewrite `movq target@GOTPCREL(%rip), %rPtr`
      // (`0x8b`) to `leaq target(%rip), %rPtr` (`0x8d`) and patch dependent
      // disp32s with their original field offsets (`delta = 0`).
      buf[gotRelOff - 2] = 0x8du;
      uint64_t nextIP = secAddr + gotRelOff + 4;
      int64_t leaDisp = static_cast<int64_t>(targetVA - nextIP);
      write32le(buf + gotRelOff, leaDisp);
      applyGotOrAnchorGroup(ctx, tree, buf);
    }
  }
};
} // namespace

const DlsRelaxHooks *X86_64::getDlsRelaxHooks() const {
  static const X86_64DlsRelaxHooks hooks;
  return &hooks;
}

static std::optional<uint64_t> getControlTransferAddend(InputSection &is,
                                                        Relocation &r) {
  // Identify a control transfer relocation for the branch-to-branch
  // optimization. A "control transfer relocation" usually means a CALL or JMP
  // target but it also includes relative vtable relocations for example.
  //
  // We require the relocation type to be PLT32. With a relocation type of PLT32
  // the value may be assumed to be used for branching directly to the symbol
  // and the addend is only used to produce the relocated value (hence the
  // effective addend is always 0). This is because if a PLT is needed the
  // addend will be added to the address of the PLT, and it doesn't make sense
  // to branch into the middle of a PLT. For example, relative vtable
  // relocations use PLT32 and 0 or a positive value as the addend but still are
  // used to branch to the symbol.
  //
  // STT_SECTION symbols are a special case on x86 because the LLVM assembler
  // uses them for branches to local symbols which are assembled as referring to
  // the section symbol with the addend equal to the symbol value - 4.
  if (r.type == R_X86_64_PLT32) {
    if (r.sym->isSection())
      return r.addend + 4;
    return 0;
  }
  return std::nullopt;
}

static std::pair<Relocation *, uint64_t>
getBranchInfoAtTarget(InputSection &is, uint64_t offset) {
  auto content = is.contentMaybeDecompress();
  if (content.size() > offset && content[offset] == 0xe9) { // JMP immediate
    auto *i = llvm::partition_point(
        is.relocations, [&](Relocation &r) { return r.offset < offset + 1; });
    // Unlike with getControlTransferAddend() it is valid to accept a PC32
    // relocation here because we know that this is actually a JMP and not some
    // other reference, so the interpretation is that we add 4 to the addend and
    // use that as the effective addend.
    if (i != is.relocations.end() && i->offset == offset + 1 &&
        (i->type == R_X86_64_PC32 || i->type == R_X86_64_PLT32)) {
      return {i, i->addend + 4};
    }
  }
  return {nullptr, 0};
}

static void redirectControlTransferRelocations(Relocation &r1,
                                               const Relocation &r2) {
  // The isSection() check handles the STT_SECTION case described above.
  // In that case the original addend is irrelevant because it referred to an
  // offset within the original target section so we overwrite it.
  //
  // The +4 is here to compensate for r2.addend which will likely be -4,
  // but may also be addend-4 in case of a PC32 branch to symbol+addend.
  if (r1.sym->isSection())
    r1.addend = r2.addend;
  else
    r1.addend += r2.addend + 4;
  r1.expr = r2.expr;
  r1.sym = r2.sym;
}

void X86_64::applyBranchToBranchOpt() const {
  applyBranchToBranchOptImpl(ctx, getControlTransferAddend,
                             getBranchInfoAtTarget,
                             redirectControlTransferRelocations);
}

// If Intel Indirect Branch Tracking is enabled, we have to emit special PLT
// entries containing endbr64 instructions. A PLT entry will be split into two
// parts, one in .plt.sec (writePlt), and the other in .plt (writeIBTPlt).
namespace {
class IntelIBT : public X86_64 {
public:
  IntelIBT(Ctx &ctx) : X86_64(ctx) { pltHeaderSize = 0; };
  void writeGotPlt(uint8_t *buf, const Symbol &s) const override;
  void writePlt(uint8_t *buf, const Symbol &sym,
                uint64_t pltEntryAddr) const override;
  void writeIBTPlt(uint8_t *buf, size_t numEntries) const override;

  static const unsigned IBTPltHeaderSize = 16;
};
} // namespace

void IntelIBT::writeGotPlt(uint8_t *buf, const Symbol &s) const {
  uint64_t va = ctx.in.ibtPlt->getVA() + IBTPltHeaderSize +
                s.getPltIdx(ctx) * pltEntrySize;
  write64le(buf, va);
}

void IntelIBT::writePlt(uint8_t *buf, const Symbol &sym,
                        uint64_t pltEntryAddr) const {
  const uint8_t Inst[] = {
      0xf3, 0x0f, 0x1e, 0xfa,       // endbr64
      0xff, 0x25, 0,    0,    0, 0, // jmpq *got(%rip)
      0x66, 0x0f, 0x1f, 0x44, 0, 0, // nop
  };
  memcpy(buf, Inst, sizeof(Inst));
  write32le(buf + 6, sym.getGotPltVA(ctx) - pltEntryAddr - 10);
}

void IntelIBT::writeIBTPlt(uint8_t *buf, size_t numEntries) const {
  writePltHeader(buf);
  buf += IBTPltHeaderSize;

  const uint8_t inst[] = {
      0xf3, 0x0f, 0x1e, 0xfa,    // endbr64
      0x68, 0,    0,    0,    0, // pushq <relocation index>
      0xe9, 0,    0,    0,    0, // jmpq plt[0]
      0x66, 0x90,                // nop
  };

  for (size_t i = 0; i < numEntries; ++i) {
    memcpy(buf, inst, sizeof(inst));
    write32le(buf + 5, i);
    write32le(buf + 10, -pltHeaderSize - sizeof(inst) * i - 30);
    buf += sizeof(inst);
  }
}

// These nonstandard PLT entries are to migtigate Spectre v2 security
// vulnerability. In order to mitigate Spectre v2, we want to avoid indirect
// branch instructions such as `jmp *GOTPLT(%rip)`. So, in the following PLT
// entries, we use a CALL followed by MOV and RET to do the same thing as an
// indirect jump. That instruction sequence is so-called "retpoline".
//
// We have two types of retpoline PLTs as a size optimization. If `-z now`
// is specified, all dynamic symbols are resolved at load-time. Thus, when
// that option is given, we can omit code for symbol lazy resolution.
namespace {
class Retpoline : public X86_64 {
public:
  Retpoline(Ctx &);
  void writeGotPlt(uint8_t *buf, const Symbol &s) const override;
  void writePltHeader(uint8_t *buf) const override;
  void writePlt(uint8_t *buf, const Symbol &sym,
                uint64_t pltEntryAddr) const override;
};

class RetpolineZNow : public X86_64 {
public:
  RetpolineZNow(Ctx &);
  void writeGotPlt(uint8_t *buf, const Symbol &s) const override {}
  void writePltHeader(uint8_t *buf) const override;
  void writePlt(uint8_t *buf, const Symbol &sym,
                uint64_t pltEntryAddr) const override;
};
} // namespace

Retpoline::Retpoline(Ctx &ctx) : X86_64(ctx) {
  pltHeaderSize = 48;
  pltEntrySize = 32;
  ipltEntrySize = 32;
}

void Retpoline::writeGotPlt(uint8_t *buf, const Symbol &s) const {
  write64le(buf, s.getPltVA(ctx) + 17);
}

void Retpoline::writePltHeader(uint8_t *buf) const {
  const uint8_t insn[] = {
      0xff, 0x35, 0,    0,    0,    0,          // 0:    pushq GOTPLT+8(%rip)
      0x4c, 0x8b, 0x1d, 0,    0,    0,    0,    // 6:    mov GOTPLT+16(%rip), %r11
      0xe8, 0x0e, 0x00, 0x00, 0x00,             // d:    callq next
      0xf3, 0x90,                               // 12: loop: pause
      0x0f, 0xae, 0xe8,                         // 14:   lfence
      0xeb, 0xf9,                               // 17:   jmp loop
      0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, // 19:   int3; .align 16
      0x4c, 0x89, 0x1c, 0x24,                   // 20: next: mov %r11, (%rsp)
      0xc3,                                     // 24:   ret
      0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, // 25:   int3; padding
      0xcc, 0xcc, 0xcc, 0xcc,                   // 2c:   int3; padding
  };
  memcpy(buf, insn, sizeof(insn));

  uint64_t gotPlt = ctx.in.gotPlt->getVA();
  uint64_t plt = ctx.in.plt->getVA();
  write32le(buf + 2, gotPlt - plt - 6 + 8);
  write32le(buf + 9, gotPlt - plt - 13 + 16);
}

void Retpoline::writePlt(uint8_t *buf, const Symbol &sym,
                         uint64_t pltEntryAddr) const {
  const uint8_t insn[] = {
      0x4c, 0x8b, 0x1d, 0, 0, 0, 0, // 0:  mov foo@GOTPLT(%rip), %r11
      0xe8, 0,    0,    0,    0,    // 7:  callq plt+0x20
      0xe9, 0,    0,    0,    0,    // c:  jmp plt+0x12
      0x68, 0,    0,    0,    0,    // 11: pushq <relocation index>
      0xe9, 0,    0,    0,    0,    // 16: jmp plt+0
      0xcc, 0xcc, 0xcc, 0xcc, 0xcc, // 1b: int3; padding
  };
  memcpy(buf, insn, sizeof(insn));

  uint64_t off = pltEntryAddr - ctx.in.plt->getVA();

  write32le(buf + 3, sym.getGotPltVA(ctx) - pltEntryAddr - 7);
  write32le(buf + 8, -off - 12 + 32);
  write32le(buf + 13, -off - 17 + 18);
  write32le(buf + 18, sym.getPltIdx(ctx));
  write32le(buf + 23, -off - 27);
}

RetpolineZNow::RetpolineZNow(Ctx &ctx) : X86_64(ctx) {
  pltHeaderSize = 32;
  pltEntrySize = 16;
  ipltEntrySize = 16;
}

void RetpolineZNow::writePltHeader(uint8_t *buf) const {
  const uint8_t insn[] = {
      0xe8, 0x0b, 0x00, 0x00, 0x00, // 0:    call next
      0xf3, 0x90,                   // 5:  loop: pause
      0x0f, 0xae, 0xe8,             // 7:    lfence
      0xeb, 0xf9,                   // a:    jmp loop
      0xcc, 0xcc, 0xcc, 0xcc,       // c:    int3; .align 16
      0x4c, 0x89, 0x1c, 0x24,       // 10: next: mov %r11, (%rsp)
      0xc3,                         // 14:   ret
      0xcc, 0xcc, 0xcc, 0xcc, 0xcc, // 15:   int3; padding
      0xcc, 0xcc, 0xcc, 0xcc, 0xcc, // 1a:   int3; padding
      0xcc,                         // 1f:   int3; padding
  };
  memcpy(buf, insn, sizeof(insn));
}

void RetpolineZNow::writePlt(uint8_t *buf, const Symbol &sym,
                             uint64_t pltEntryAddr) const {
  const uint8_t insn[] = {
      0x4c, 0x8b, 0x1d, 0,    0, 0, 0, // mov foo@GOTPLT(%rip), %r11
      0xe9, 0,    0,    0,    0,       // jmp plt+0
      0xcc, 0xcc, 0xcc, 0xcc,          // int3; padding
  };
  memcpy(buf, insn, sizeof(insn));

  write32le(buf + 3, sym.getGotPltVA(ctx) - pltEntryAddr - 7);
  write32le(buf + 8, ctx.in.plt->getVA() - pltEntryAddr - 12);
}

void elf::setX86_64TargetInfo(Ctx &ctx) {
  if (ctx.arg.zRetpolineplt) {
    if (ctx.arg.zNow)
      ctx.target.reset(new RetpolineZNow(ctx));
    else
      ctx.target.reset(new Retpoline(ctx));
    return;
  }

  if (ctx.arg.andFeatures & GNU_PROPERTY_X86_FEATURE_1_IBT)
    ctx.target.reset(new IntelIBT(ctx));
  else
    ctx.target.reset(new X86_64(ctx));
}
