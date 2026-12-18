//===- AArch64.cpp --------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "DlsRelax.h"
#include "InputFiles.h"
#include "OutputSections.h"
#include "RelocScan.h"
#include "Symbols.h"
#include "SyntheticSections.h"
#include "Target.h"
#include "TargetImpl.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/Support/Endian.h"

using namespace llvm;
using namespace llvm::support::endian;
using namespace llvm::ELF;
using namespace lld;
using namespace lld::elf;

// Page(Expr) is the page address of the expression Expr, defined
// as (Expr & ~0xFFF). (This applies even if the machine page size
// supported by the platform has a different value.)
uint64_t elf::getAArch64Page(uint64_t expr) {
  return expr & ~static_cast<uint64_t>(0xFFF);
}

// A BTI landing pad is a valid target for an indirect branch when the Branch
// Target Identification has been enabled.  As linker generated branches are
// via x16 the BTI landing pads are defined as: BTI C, BTI J, BTI JC, PACIASP,
// PACIBSP.
bool elf::isAArch64BTILandingPad(Ctx &ctx, Symbol &s, int64_t a) {
  // PLT entries accessed indirectly have a BTI c.
  if (s.isInPlt(ctx))
    return true;
  Defined *d = dyn_cast<Defined>(&s);
  InputSection *isec = d->section;
  if (!isec || !isec->isDirectToOS())
    // All places that we cannot disassemble are responsible for making
    // the target a BTI landing pad.
    return true;
  uint64_t off = d->value + a;
  // Likely user error, but protect ourselves against out of bounds
  // access.
  if (off >= isec->getSize())
    return true;
  const uint8_t *buf = isec->content().begin();
  // Synthetic sections may have a size but empty data - Assume that they won't
  // contain a landing pad
  if (buf == nullptr && isa<SyntheticSection>(isec))
    return false;

  const uint32_t instr = read32le(buf + off);
  // All BTI instructions are HINT instructions which all have same encoding
  // apart from bits [11:5]
  if ((instr & 0xd503201f) == 0xd503201f &&
      is_contained({/*PACIASP*/ 0xd503233f, /*PACIBSP*/ 0xd503237f,
                    /*BTI C*/ 0xd503245f, /*BTI J*/ 0xd503249f,
                    /*BTI JC*/ 0xd50324df},
                   instr))
    return true;
  return false;
}

namespace {
class AArch64 : public TargetInfo {
public:
  AArch64(Ctx &);
  RelExpr getRelExpr(RelType type, const Symbol &s,
                     const uint8_t *loc) const override;
  RelType getDynRel(RelType type) const override;
  int64_t getImplicitAddend(const uint8_t *buf, RelType type) const override;
  void writeGotPlt(uint8_t *buf, const Symbol &s) const override;
  void writeIgotPlt(uint8_t *buf, const Symbol &s) const override;
  void writePltHeader(uint8_t *buf) const override;
  void writePlt(uint8_t *buf, const Symbol &sym,
                uint64_t pltEntryAddr) const override;
  void scanSectionImpl(InputSection &sec, ArrayRef<Elf_Rela> rels,
                       unsigned shard) override;
  const DlsRelaxHooks *getDlsRelaxHooks() const override;
  bool needsThunk(RelExpr expr, RelType type, const InputFile *file,
                  uint64_t branchAddr, const Symbol &s,
                  int64_t a) const override;
  uint32_t getThunkSectionSpacing() const override;
  bool inBranchRange(RelType type, uint64_t src, uint64_t dst) const override;
  bool usesOnlyLowPageBits(RelType type) const override;
  void relocate(uint8_t *loc, const Relocation &rel,
                uint64_t val) const override;
  void relocateAlloc(InputSection &sec, uint8_t *buf) const override;
  void applyBranchToBranchOpt() const override;

private:
  void relaxTlsGdToLe(uint8_t *loc, const Relocation &rel, uint64_t val) const;
  void relaxTlsGdToIe(uint8_t *loc, const Relocation &rel, uint64_t val) const;
  void relaxTlsIeToLe(uint8_t *loc, const Relocation &rel, uint64_t val) const;
  void relaxAuthTlsDescForNonPreemptibleUndefined(uint8_t *loc,
                                                  const Relocation &rel) const;
};

struct AArch64Relaxer {
  Ctx &ctx;
  SmallPtrSet<Symbol *, 32> unsafeToRelaxAdrpLdr;

  AArch64Relaxer(Ctx &ctx, ArrayRef<Relocation> relocs, uint64_t secAddr,
                 uint8_t *buf);
  bool tryRelaxAdrpAdd(const Relocation &adrpRel, const Relocation &addRel,
                       uint64_t secAddr, uint8_t *buf) const;
  bool tryRelaxAdrpLdr(const Relocation &adrpRel, const Relocation &ldrRel,
                       uint64_t secAddr, uint8_t *buf) const;
  bool isLegalAdrpLdrRelaxationCandidate(const Relocation &adrpRel,
                                         const Relocation &ldrRel,
                                         uint64_t secAddr, uint8_t *buf) const;
};
} // namespace

// Return the bits [Start, End] from Val shifted Start bits.
// For instance, getBits(0xF0, 4, 8) returns 0xF.
static uint64_t getBits(uint64_t val, int start, int end) {
  uint64_t mask = ((uint64_t)1 << (end + 1 - start)) - 1;
  return (val >> start) & mask;
}

AArch64::AArch64(Ctx &ctx) : TargetInfo(ctx) {
  copyRel = R_AARCH64_COPY;
  relativeRel = R_AARCH64_RELATIVE;
  dlsRelativeRel = R_AARCH64_DLS_RELATIVE;
  iRelativeRel = R_AARCH64_IRELATIVE;
  iRelSymbolicRel = R_AARCH64_FUNCINIT64;
  gotRel = R_AARCH64_GLOB_DAT;
  pltRel = R_AARCH64_JUMP_SLOT;
  symbolicRel = R_AARCH64_ABS64;
  tlsDescRel = R_AARCH64_TLSDESC;
  tlsGotRel = R_AARCH64_TLS_TPREL64;
  pltHeaderSize = 32;
  pltEntrySize = 16;
  ipltEntrySize = 16;
  defaultMaxPageSize = 65536;

  // Align to the 2 MiB page size (known as a superpage or huge page).
  // FreeBSD automatically promotes 2 MiB-aligned allocations.
  defaultImageBase = 0x200000;

  needsThunks = true;
}

// Only needed to support relocations used by relocateNonAlloc and
// preprocessRelocs.
RelExpr AArch64::getRelExpr(RelType type, const Symbol &s,
                            const uint8_t *loc) const {
  switch (type) {
  case R_AARCH64_ABS32:
  case R_AARCH64_ABS64:
    return R_ABS;
  case R_AARCH64_PREL32:
  case R_AARCH64_PREL64:
    return R_PC;
  case R_AARCH64_TLS_DTPREL64:
    return R_DTPREL;
  case R_AARCH64_NONE:
    return R_NONE;
  default:
    Err(ctx) << getErrorLoc(ctx, loc) << "unknown relocation (" << type.v
             << ") against symbol " << &s;
    return R_NONE;
  }
}

bool AArch64::usesOnlyLowPageBits(RelType type) const {
  switch (type) {
  default:
    return false;
  case R_AARCH64_ADD_ABS_LO12_NC:
  case R_AARCH64_LD64_GOT_LO12_NC:
  case R_AARCH64_AUTH_LD64_GOT_LO12_NC:
  case R_AARCH64_AUTH_GOT_ADD_LO12_NC:
  case R_AARCH64_LDST128_ABS_LO12_NC:
  case R_AARCH64_LDST16_ABS_LO12_NC:
  case R_AARCH64_LDST32_ABS_LO12_NC:
  case R_AARCH64_LDST64_ABS_LO12_NC:
  case R_AARCH64_LDST8_ABS_LO12_NC:
  case R_AARCH64_TLSDESC_ADD_LO12:
  case R_AARCH64_TLSDESC_LD64_LO12:
  case R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC:
    return true;
  }
}

void AArch64::scanSectionImpl(InputSection &sec, ArrayRef<Elf_Rela> rels,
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

    auto handleTlsDescAuth = [&sym, &sec, type, offset,
                              addend](RelExpr tlsdescExpr) {
      if (sym.isUndefined() && !sym.isPreemptible) {
        // Resolves to `addend`. Handle in
        // relaxAuthTlsDescForNonPreemptibleUndefined
        sec.addReloc({R_TPREL, type, offset, addend, &sym});
      } else {
        sym.setFlags(NEEDS_TLSDESC_AUTH);
        sec.addReloc({tlsdescExpr, type, offset, addend, &sym});
      }
    };

    switch (type) {
    case R_AARCH64_NONE:
      continue;

    // Absolute relocations:
    case R_AARCH64_ABS16:
    case R_AARCH64_ABS32:
    case R_AARCH64_ABS64:
    case R_AARCH64_FUNCINIT64:
    case R_AARCH64_ADD_ABS_LO12_NC:
    case R_AARCH64_LDST128_ABS_LO12_NC:
    case R_AARCH64_LDST16_ABS_LO12_NC:
    case R_AARCH64_LDST32_ABS_LO12_NC:
    case R_AARCH64_LDST64_ABS_LO12_NC:
    case R_AARCH64_LDST8_ABS_LO12_NC:
    case R_AARCH64_MOVW_SABS_G0:
    case R_AARCH64_MOVW_SABS_G1:
    case R_AARCH64_MOVW_SABS_G2:
    case R_AARCH64_MOVW_UABS_G0:
    case R_AARCH64_MOVW_UABS_G0_NC:
    case R_AARCH64_MOVW_UABS_G1:
    case R_AARCH64_MOVW_UABS_G1_NC:
    case R_AARCH64_MOVW_UABS_G2:
    case R_AARCH64_MOVW_UABS_G2_NC:
    case R_AARCH64_MOVW_UABS_G3:
      expr = R_ABS;
      break;

    case R_AARCH64_AUTH_ABS64:
      expr = RE_AARCH64_AUTH;
      break;

    case R_AARCH64_PATCHINST:
      if (!isAbsolute(sym))
        Err(ctx) << getErrorLoc(ctx, sec.content().data() + offset)
                 << "R_AARCH64_PATCHINST relocation against non-absolute "
                    "symbol "
                 << &sym;
      expr = R_ABS;
      break;

    // PC-relative relocations:
    case R_AARCH64_PREL16:
    case R_AARCH64_PREL32:
    case R_AARCH64_PREL64:
    case R_AARCH64_ADR_PREL_LO21:
    case R_AARCH64_LD_PREL_LO19:
    case R_AARCH64_MOVW_PREL_G0:
    case R_AARCH64_MOVW_PREL_G0_NC:
    case R_AARCH64_MOVW_PREL_G1:
    case R_AARCH64_MOVW_PREL_G1_NC:
    case R_AARCH64_MOVW_PREL_G2:
    case R_AARCH64_MOVW_PREL_G2_NC:
    case R_AARCH64_MOVW_PREL_G3:
      rs.processR_PC(type, offset, addend, sym);
      continue;

    // Page-PC relocations:
    case R_AARCH64_ADR_PREL_PG_HI21:
    case R_AARCH64_ADR_PREL_PG_HI21_NC:
      expr = RE_AARCH64_PAGE_PC;
      break;

    // PLT-generating relocations:
    case R_AARCH64_PLT32:
      sym.thunkAccessed = true;
      [[fallthrough]];
    case R_AARCH64_CALL26:
    case R_AARCH64_CONDBR19:
    case R_AARCH64_JUMP26:
    case R_AARCH64_TSTBR14:
      rs.processR_PLT_PC(type, offset, addend, sym);
      continue;

    // GOT relocations:
    case R_AARCH64_ADR_GOT_PAGE:
      expr = RE_AARCH64_GOT_PAGE_PC;
      break;
    case R_AARCH64_LD64_GOT_LO12_NC:
      expr = R_GOT;
      break;
    case R_AARCH64_LD64_GOTPAGE_LO15:
      expr = RE_AARCH64_GOT_PAGE;
      break;
    case R_AARCH64_GOTPCREL32:
    case R_AARCH64_GOT_LD_PREL19:
      expr = R_GOT_PC;
      break;
    // Defer DLS GOT relaxation relocations to DlsRelax so candidate symbols do
    // not prematurely allocate individual GOT entries before anchor sharing or
    // non-DLS PC-relative folding runs.
    case R_AARCH64_DLS_GOT_LO12:
    case R_AARCH64_DLS_LDST12:
    case R_AARCH64_DLS_ADD12:
      sec.addReloc({R_DLS_RELAX, type, offset, addend, &sym});
      continue;

    // AUTH GOT relocations. Handle flags here, as rs.process assumes R_GOT is a
    // normal non-AUTH GOT entry.
    case R_AARCH64_AUTH_LD64_GOT_LO12_NC:
    case R_AARCH64_AUTH_GOT_ADD_LO12_NC:
      sym.setFlags(NEEDS_GOT_AUTH);
      rs.processAux(R_GOT, type, offset, sym, addend);
      continue;
    case R_AARCH64_AUTH_GOT_LD_PREL19:
    case R_AARCH64_AUTH_GOT_ADR_PREL_LO21:
      sym.setFlags(NEEDS_GOT_AUTH);
      rs.processAux(R_GOT_PC, type, offset, sym, addend);
      continue;
    case R_AARCH64_AUTH_ADR_GOT_PAGE:
      sym.setFlags(NEEDS_GOT_AUTH);
      rs.processAux(RE_AARCH64_GOT_PAGE_PC, type, offset, sym, addend);
      continue;

    // TLS LE relocations:
    case R_AARCH64_TLSLE_ADD_TPREL_HI12:
    case R_AARCH64_TLSLE_ADD_TPREL_LO12:
    case R_AARCH64_TLSLE_ADD_TPREL_LO12_NC:
    case R_AARCH64_TLSLE_LDST8_TPREL_LO12:
    case R_AARCH64_TLSLE_LDST8_TPREL_LO12_NC:
    case R_AARCH64_TLSLE_LDST16_TPREL_LO12:
    case R_AARCH64_TLSLE_LDST16_TPREL_LO12_NC:
    case R_AARCH64_TLSLE_LDST32_TPREL_LO12:
    case R_AARCH64_TLSLE_LDST32_TPREL_LO12_NC:
    case R_AARCH64_TLSLE_LDST64_TPREL_LO12:
    case R_AARCH64_TLSLE_LDST64_TPREL_LO12_NC:
    case R_AARCH64_TLSLE_LDST128_TPREL_LO12:
    case R_AARCH64_TLSLE_LDST128_TPREL_LO12_NC:
    case R_AARCH64_TLSLE_MOVW_TPREL_G0:
    case R_AARCH64_TLSLE_MOVW_TPREL_G0_NC:
    case R_AARCH64_TLSLE_MOVW_TPREL_G1:
    case R_AARCH64_TLSLE_MOVW_TPREL_G1_NC:
    case R_AARCH64_TLSLE_MOVW_TPREL_G2:
      if (rs.checkTlsLe(offset, sym, type))
        continue;
      expr = R_TPREL;
      break;

    // TLS IE relocations:
    case R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21:
      rs.handleTlsIe(RE_AARCH64_GOT_PAGE_PC, type, offset, addend, sym);
      continue;
    case R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC:
      rs.handleTlsIe(R_GOT, type, offset, addend, sym);
      continue;

    // TLSDESC relocations:
    case R_AARCH64_TLSDESC_ADR_PAGE21:
      rs.handleTlsDesc(RE_AARCH64_TLSDESC_PAGE, RE_AARCH64_GOT_PAGE_PC, type,
                       offset, addend, sym);
      continue;
    case R_AARCH64_TLSDESC_LD64_LO12:
    case R_AARCH64_TLSDESC_ADD_LO12:
      rs.handleTlsDesc(R_TLSDESC, R_GOT, type, offset, addend, sym);
      continue;
    case R_AARCH64_TLSDESC_CALL:
      if (!ctx.arg.shared)
        sec.addReloc({R_TPREL, type, offset, addend, &sym});
      continue;

    // AUTH TLSDESC relocations. Do not optimize to LE/IE because PAUTHELF64
    // only supports the descriptor based TLS (TLSDESC).
    // https://github.com/ARM-software/abi-aa/blob/main/pauthabielf64/pauthabielf64.rst#general-restrictions
    case R_AARCH64_AUTH_TLSDESC_ADR_PAGE21:
      handleTlsDescAuth(RE_AARCH64_TLSDESC_PAGE);
      continue;
    case R_AARCH64_AUTH_TLSDESC_LD64_LO12:
    case R_AARCH64_AUTH_TLSDESC_ADD_LO12:
      handleTlsDescAuth(R_TLSDESC);
      continue;
    case R_AARCH64_AUTH_TLSDESC_CALL:
      if (sym.isUndefined() && !sym.isPreemptible)
        sec.addReloc({R_TPREL, type, offset, addend, &sym});
      else
        sym.setFlags(NEEDS_TLSDESC_AUTH);
      continue;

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

RelType AArch64::getDynRel(RelType type) const {
  if (type == R_AARCH64_ABS64 || type == R_AARCH64_AUTH_ABS64 ||
      type == R_AARCH64_FUNCINIT64)
    return type;
  return R_AARCH64_NONE;
}

int64_t AArch64::getImplicitAddend(const uint8_t *buf, RelType type) const {
  switch (type) {
  case R_AARCH64_TLSDESC:
    return read64(ctx, buf + 8);
  case R_AARCH64_NONE:
  case R_AARCH64_GLOB_DAT:
  case R_AARCH64_AUTH_GLOB_DAT:
  case R_AARCH64_JUMP_SLOT:
    return 0;
  case R_AARCH64_ABS16:
  case R_AARCH64_PREL16:
    return SignExtend64<16>(read16(ctx, buf));
  case R_AARCH64_ABS32:
  case R_AARCH64_PREL32:
  case R_AARCH64_AUTH_DLS_RELATIVE:
    return SignExtend64<32>(read32(ctx, buf));
  case R_AARCH64_ABS64:
  case R_AARCH64_PREL64:
  case R_AARCH64_RELATIVE:
  case R_AARCH64_DLS_RELATIVE:
  case R_AARCH64_IRELATIVE:
  case R_AARCH64_TLS_TPREL64:
    return read64(ctx, buf);

    // The following relocation types all point at instructions, and
    // relocate an immediate field in the instruction.
    //
    // The general rule, from AAELF64 §5.7.2 "Addends and PC-bias",
    // says: "If the relocation relocates an instruction the immediate
    // field of the instruction is extracted, scaled as required by
    // the instruction field encoding, and sign-extended to 64 bits".

    // The R_AARCH64_MOVW family operates on wide MOV/MOVK/MOVZ
    // instructions, which have a 16-bit immediate field with its low
    // bit in bit 5 of the instruction encoding. When the immediate
    // field is used as an implicit addend for REL-type relocations,
    // it is treated as added to the low bits of the output value, not
    // shifted depending on the relocation type.
    //
    // This allows REL relocations to express the requirement 'please
    // add 12345 to this symbol value and give me the four 16-bit
    // chunks of the result', by putting the same addend 12345 in all
    // four instructions. Carries between the 16-bit chunks are
    // handled correctly, because the whole 64-bit addition is done
    // once per relocation.
  case R_AARCH64_MOVW_UABS_G0:
  case R_AARCH64_MOVW_UABS_G0_NC:
  case R_AARCH64_MOVW_UABS_G1:
  case R_AARCH64_MOVW_UABS_G1_NC:
  case R_AARCH64_MOVW_UABS_G2:
  case R_AARCH64_MOVW_UABS_G2_NC:
  case R_AARCH64_MOVW_UABS_G3:
    return SignExtend64<16>(getBits(read32le(buf), 5, 20));

    // R_AARCH64_TSTBR14 points at a TBZ or TBNZ instruction, which
    // has a 14-bit offset measured in instructions, i.e. shifted left
    // by 2.
  case R_AARCH64_TSTBR14:
    return SignExtend64<16>(getBits(read32le(buf), 5, 18) << 2);

    // R_AARCH64_CONDBR19 operates on the ordinary B.cond instruction,
    // which has a 19-bit offset measured in instructions.
    //
    // R_AARCH64_LD_PREL_LO19 operates on the LDR (literal)
    // instruction, which also has a 19-bit offset, measured in 4-byte
    // chunks. So the calculation is the same as for
    // R_AARCH64_CONDBR19.
  case R_AARCH64_CONDBR19:
  case R_AARCH64_LD_PREL_LO19:
    return SignExtend64<21>(getBits(read32le(buf), 5, 23) << 2);

    // R_AARCH64_ADD_ABS_LO12_NC operates on ADD (immediate). The
    // immediate can optionally be shifted left by 12 bits, but this
    // relocation is intended for the case where it is not.
  case R_AARCH64_ADD_ABS_LO12_NC:
  case R_AARCH64_DLS_ADD12:
    return SignExtend64<12>(getBits(read32le(buf), 10, 21));
    // R_AARCH64_DLS_GOT_LO12 operates on a 64-bit unsigned-immediate LDR
    // instruction whose 12-bit immediate is scaled by 8 bytes.
  case R_AARCH64_DLS_GOT_LO12:
    return getBits(read32le(buf), 10, 21) << 3;
    // R_AARCH64_DLS_LDST12 operates on any unsigned-immediate load or store
    // instruction; the access scale is 1 << size except for 128-bit SIMD
    // accesses, which are encoded with V=1, size=0, opc1=1 (shift 4).
  case R_AARCH64_DLS_LDST12: {
    uint32_t insn = read32le(buf);
    uint32_t size = insn >> 30;
    bool isSimd = (insn >> 26) & 1;
    bool opc1 = (insn >> 23) & 1;
    unsigned shift = (isSimd && size == 0 && opc1) ? 4 : size;
    return getBits(insn, 10, 21) << shift;
  }

    // R_AARCH64_ADR_PREL_LO21 operates on an ADR instruction, whose
    // 21-bit immediate is split between two bits high up in the word
    // (in fact the two _lowest_ order bits of the value) and 19 bits
    // lower down.
    //
    // R_AARCH64_ADR_PREL_PG_HI21[_NC] operate on an ADRP instruction,
    // which encodes the immediate in the same way, but will shift it
    // left by 12 bits when the instruction executes. For the same
    // reason as the MOVW family, we don't apply that left shift here.
  case R_AARCH64_ADR_PREL_LO21:
  case R_AARCH64_ADR_PREL_PG_HI21:
  case R_AARCH64_ADR_PREL_PG_HI21_NC:
    return SignExtend64<21>((getBits(read32le(buf), 5, 23) << 2) |
                            getBits(read32le(buf), 29, 30));

    // R_AARCH64_{JUMP,CALL}26 operate on B and BL, which have a
    // 26-bit offset measured in instructions.
  case R_AARCH64_JUMP26:
  case R_AARCH64_CALL26:
    return SignExtend64<28>(getBits(read32le(buf), 0, 25) << 2);

  default:
    InternalErr(ctx, buf) << "cannot read addend for relocation " << type;
    return 0;
  }
}

void AArch64::writeGotPlt(uint8_t *buf, const Symbol &) const {
  write64(ctx, buf, ctx.in.plt->getVA());
}

void AArch64::writeIgotPlt(uint8_t *buf, const Symbol &s) const {
  if (ctx.arg.writeAddends)
    write64(ctx, buf, s.getVA(ctx));
}

void AArch64::writePltHeader(uint8_t *buf) const {
  const uint8_t pltData[] = {
      0xf0, 0x7b, 0xbf, 0xa9, // stp    x16, x30, [sp,#-16]!
      0x10, 0x00, 0x00, 0x90, // adrp   x16, Page(&(.got.plt[2]))
      0x11, 0x02, 0x40, 0xf9, // ldr    x17, [x16, Offset(&(.got.plt[2]))]
      0x10, 0x02, 0x00, 0x91, // add    x16, x16, Offset(&(.got.plt[2]))
      0x20, 0x02, 0x1f, 0xd6, // br     x17
      0x1f, 0x20, 0x03, 0xd5, // nop
      0x1f, 0x20, 0x03, 0xd5, // nop
      0x1f, 0x20, 0x03, 0xd5  // nop
  };
  memcpy(buf, pltData, sizeof(pltData));

  uint64_t got = ctx.in.gotPlt->getVA();
  uint64_t plt = ctx.in.plt->getVA();
  relocateNoSym(buf + 4, R_AARCH64_ADR_PREL_PG_HI21,
                getAArch64Page(got + 16) - getAArch64Page(plt + 4));
  relocateNoSym(buf + 8, R_AARCH64_LDST64_ABS_LO12_NC, got + 16);
  relocateNoSym(buf + 12, R_AARCH64_ADD_ABS_LO12_NC, got + 16);
}

void AArch64::writePlt(uint8_t *buf, const Symbol &sym,
                       uint64_t pltEntryAddr) const {
  const uint8_t inst[] = {
      0x10, 0x00, 0x00, 0x90, // adrp x16, Page(&(.got.plt[n]))
      0x11, 0x02, 0x40, 0xf9, // ldr  x17, [x16, Offset(&(.got.plt[n]))]
      0x10, 0x02, 0x00, 0x91, // add  x16, x16, Offset(&(.got.plt[n]))
      0x20, 0x02, 0x1f, 0xd6  // br   x17
  };
  memcpy(buf, inst, sizeof(inst));

  uint64_t gotPltEntryAddr = sym.getGotPltVA(ctx);
  relocateNoSym(buf, R_AARCH64_ADR_PREL_PG_HI21,
                getAArch64Page(gotPltEntryAddr) - getAArch64Page(pltEntryAddr));
  relocateNoSym(buf + 4, R_AARCH64_LDST64_ABS_LO12_NC, gotPltEntryAddr);
  relocateNoSym(buf + 8, R_AARCH64_ADD_ABS_LO12_NC, gotPltEntryAddr);
}

bool AArch64::needsThunk(RelExpr expr, RelType type, const InputFile *file,
                         uint64_t branchAddr, const Symbol &s,
                         int64_t a) const {
  // If s is an undefined weak symbol and does not have a PLT entry then it will
  // be resolved as a branch to the next instruction. If it is hidden, its
  // binding has been converted to local, so we just check isUndefined() here. A
  // undefined non-weak symbol will have been errored.
  if (s.isUndefined() && !s.isInPlt(ctx))
    return false;
  // ELF for the ARM 64-bit architecture, section Call and Jump relocations
  // only permits range extension thunks for R_AARCH64_CALL26 and
  // R_AARCH64_JUMP26 relocation types.
  if (type != R_AARCH64_CALL26 && type != R_AARCH64_JUMP26 &&
      type != R_AARCH64_PLT32)
    return false;
  uint64_t dst = expr == R_PLT_PC ? s.getPltVA(ctx) : s.getVA(ctx, a);
  return !inBranchRange(type, branchAddr, dst);
}

uint32_t AArch64::getThunkSectionSpacing() const {
  // See comment in Arch/ARM.cpp for a more detailed explanation of
  // getThunkSectionSpacing(). For AArch64 the only branches we are permitted to
  // Thunk have a range of +/- 128 MiB
  return (128 * 1024 * 1024) - 0x30000;
}

bool AArch64::inBranchRange(RelType type, uint64_t src, uint64_t dst) const {
  if (type != R_AARCH64_CALL26 && type != R_AARCH64_JUMP26 &&
      type != R_AARCH64_PLT32)
    return true;
  // The AArch64 call and unconditional branch instructions have a range of
  // +/- 128 MiB. The PLT32 relocation supports a range up to +/- 2 GiB.
  uint64_t range =
      type == R_AARCH64_PLT32 ? (UINT64_C(1) << 31) : (128 * 1024 * 1024);
  if (dst > src) {
    // Immediate of branch is signed.
    range -= 4;
    return dst - src <= range;
  }
  return src - dst <= range;
}

static void write32AArch64Addr(uint8_t *l, uint64_t imm) {
  uint32_t immLo = (imm & 0x3) << 29;
  uint32_t immHi = (imm & 0x1FFFFC) << 3;
  uint64_t mask = (0x3 << 29) | (0x1FFFFC << 3);
  write32le(l, (read32le(l) & ~mask) | immLo | immHi);
}

static void writeMaskedBits32le(uint8_t *p, int32_t v, uint32_t mask) {
  write32le(p, (read32le(p) & ~mask) | v);
}

// Update the immediate field in a AARCH64 ldr, str, and add instruction.
static void write32Imm12(uint8_t *l, uint64_t imm) {
  writeMaskedBits32le(l, (imm & 0xFFF) << 10, 0xFFF << 10);
}

// Update the immediate field in an AArch64 movk, movn or movz instruction
// for a signed relocation, and update the opcode of a movn or movz instruction
// to match the sign of the operand.
static void writeSMovWImm(uint8_t *loc, uint32_t imm) {
  uint32_t inst = read32le(loc);
  // Opcode field is bits 30, 29, with 10 = movz, 00 = movn and 11 = movk.
  if (!(inst & (1 << 29))) {
    // movn or movz.
    if (imm & 0x10000) {
      // Change opcode to movn, which takes an inverted operand.
      imm ^= 0xFFFF;
      inst &= ~(1 << 30);
    } else {
      // Change opcode to movz.
      inst |= 1 << 30;
    }
  }
  write32le(loc, inst | ((imm & 0xFFFF) << 5));
}

void AArch64::relocate(uint8_t *loc, const Relocation &rel,
                       uint64_t val) const {
  switch (rel.type) {
  case R_AARCH64_ABS16:
    checkIntUInt(ctx, loc, val, 16, rel);
    write16(ctx, loc, val);
    break;
  case R_AARCH64_PREL16:
    checkInt(ctx, loc, val, 16, rel);
    write16(ctx, loc, val);
    break;
  case R_AARCH64_ABS32:
    checkIntUInt(ctx, loc, val, 32, rel);
    write32(ctx, loc, val);
    break;
  case R_AARCH64_PATCHINST:
    if (!rel.sym->isUndefined()) {
      checkUInt(ctx, loc, val, 32, rel);
      write32le(loc, val);
    }
    break;
  case R_AARCH64_PREL32:
  case R_AARCH64_PLT32:
  case R_AARCH64_GOTPCREL32:
    checkInt(ctx, loc, val, 32, rel);
    write32(ctx, loc, val);
    break;
  case R_AARCH64_ABS64:
    write64(ctx, loc, val);
    break;
  case R_AARCH64_PREL64:
    write64(ctx, loc, val);
    break;
  case R_AARCH64_AUTH_ABS64:
    if (rel.sym->isUndefined() && !rel.sym->isPreemptible) {
      // Resolve to the addend. No dynamic relocation and corresponding signing
      // schema encoding is needed.
      write64(ctx, loc, val);
    } else {
      // This is used for the addend of a .relr.auth.dyn entry,
      // which is a 32-bit value; the upper 32 bits are used to
      // encode the schema.
      checkInt(ctx, loc, val, 32, rel);
      write32(ctx, loc, val);
    }
    break;
  case R_AARCH64_TLS_DTPREL64:
    write64(ctx, loc, val);
    break;
  case R_AARCH64_ADD_ABS_LO12_NC:
  case R_AARCH64_AUTH_GOT_ADD_LO12_NC:
    write32Imm12(loc, val);
    break;
  case R_AARCH64_ADR_GOT_PAGE:
  case R_AARCH64_AUTH_ADR_GOT_PAGE:
  case R_AARCH64_ADR_PREL_PG_HI21:
  case R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21:
  case R_AARCH64_TLSDESC_ADR_PAGE21:
  case R_AARCH64_AUTH_TLSDESC_ADR_PAGE21:
    checkInt(ctx, loc, val, 33, rel);
    [[fallthrough]];
  case R_AARCH64_ADR_PREL_PG_HI21_NC:
    write32AArch64Addr(loc, val >> 12);
    break;
  case R_AARCH64_ADR_PREL_LO21:
  case R_AARCH64_AUTH_GOT_ADR_PREL_LO21:
    checkInt(ctx, loc, val, 21, rel);
    write32AArch64Addr(loc, val);
    break;
  case R_AARCH64_JUMP26:
    // Normally we would just write the bits of the immediate field, however
    // when patching instructions for the cpu errata fix -fix-cortex-a53-843419
    // we want to replace a non-branch instruction with a branch immediate
    // instruction. By writing all the bits of the instruction including the
    // opcode and the immediate (0 001 | 01 imm26) we can do this
    // transformation by placing a R_AARCH64_JUMP26 relocation at the offset of
    // the instruction we want to patch.
    write32le(loc, 0x14000000);
    [[fallthrough]];
  case R_AARCH64_CALL26:
    checkInt(ctx, loc, val, 28, rel);
    writeMaskedBits32le(loc, (val & 0x0FFFFFFC) >> 2, 0x0FFFFFFC >> 2);
    break;
  case R_AARCH64_CONDBR19:
  case R_AARCH64_LD_PREL_LO19:
  case R_AARCH64_GOT_LD_PREL19:
  case R_AARCH64_AUTH_GOT_LD_PREL19:
    checkAlignment(ctx, loc, val, 4, rel);
    checkInt(ctx, loc, val, 21, rel);
    writeMaskedBits32le(loc, (val & 0x1FFFFC) << 3, 0x1FFFFC << 3);
    break;
  case R_AARCH64_TLSLE_LDST8_TPREL_LO12:
    checkUInt(ctx, loc, val, 12, rel);
    [[fallthrough]];
  case R_AARCH64_LDST8_ABS_LO12_NC:
  case R_AARCH64_TLSLE_LDST8_TPREL_LO12_NC:
    write32Imm12(loc, getBits(val, 0, 11));
    break;
  case R_AARCH64_TLSLE_LDST16_TPREL_LO12:
    checkUInt(ctx, loc, val, 12, rel);
    [[fallthrough]];
  case R_AARCH64_LDST16_ABS_LO12_NC:
  case R_AARCH64_TLSLE_LDST16_TPREL_LO12_NC:
    checkAlignment(ctx, loc, val, 2, rel);
    write32Imm12(loc, getBits(val, 1, 11));
    break;
  case R_AARCH64_TLSLE_LDST32_TPREL_LO12:
    checkUInt(ctx, loc, val, 12, rel);
    [[fallthrough]];
  case R_AARCH64_LDST32_ABS_LO12_NC:
  case R_AARCH64_TLSLE_LDST32_TPREL_LO12_NC:
    checkAlignment(ctx, loc, val, 4, rel);
    write32Imm12(loc, getBits(val, 2, 11));
    break;
  case R_AARCH64_TLSLE_LDST64_TPREL_LO12:
    checkUInt(ctx, loc, val, 12, rel);
    [[fallthrough]];
  case R_AARCH64_LDST64_ABS_LO12_NC:
  case R_AARCH64_LD64_GOT_LO12_NC:
  case R_AARCH64_AUTH_LD64_GOT_LO12_NC:
  case R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC:
  case R_AARCH64_TLSLE_LDST64_TPREL_LO12_NC:
  case R_AARCH64_TLSDESC_LD64_LO12:
  case R_AARCH64_AUTH_TLSDESC_LD64_LO12:
    checkAlignment(ctx, loc, val, 8, rel);
    write32Imm12(loc, getBits(val, 3, 11));
    break;
  case R_AARCH64_TLSLE_LDST128_TPREL_LO12:
    checkUInt(ctx, loc, val, 12, rel);
    [[fallthrough]];
  case R_AARCH64_LDST128_ABS_LO12_NC:
  case R_AARCH64_TLSLE_LDST128_TPREL_LO12_NC:
    checkAlignment(ctx, loc, val, 16, rel);
    write32Imm12(loc, getBits(val, 4, 11));
    break;
  case R_AARCH64_LD64_GOTPAGE_LO15:
    checkAlignment(ctx, loc, val, 8, rel);
    write32Imm12(loc, getBits(val, 3, 14));
    break;
  case R_AARCH64_MOVW_UABS_G0:
    checkUInt(ctx, loc, val, 16, rel);
    [[fallthrough]];
  case R_AARCH64_MOVW_UABS_G0_NC:
    writeMaskedBits32le(loc, (val & 0xFFFF) << 5, 0xFFFF << 5);
    break;
  case R_AARCH64_MOVW_UABS_G1:
    checkUInt(ctx, loc, val, 32, rel);
    [[fallthrough]];
  case R_AARCH64_MOVW_UABS_G1_NC:
    writeMaskedBits32le(loc, (val & 0xFFFF0000) >> 11, 0xFFFF0000 >> 11);
    break;
  case R_AARCH64_MOVW_UABS_G2:
    checkUInt(ctx, loc, val, 48, rel);
    [[fallthrough]];
  case R_AARCH64_MOVW_UABS_G2_NC:
    writeMaskedBits32le(loc, (val & 0xFFFF00000000) >> 27,
                        0xFFFF00000000 >> 27);
    break;
  case R_AARCH64_MOVW_UABS_G3:
    writeMaskedBits32le(loc, (val & 0xFFFF000000000000) >> 43,
                        0xFFFF000000000000 >> 43);
    break;
  case R_AARCH64_MOVW_PREL_G0:
  case R_AARCH64_MOVW_SABS_G0:
  case R_AARCH64_TLSLE_MOVW_TPREL_G0:
    checkInt(ctx, loc, val, 17, rel);
    [[fallthrough]];
  case R_AARCH64_MOVW_PREL_G0_NC:
  case R_AARCH64_TLSLE_MOVW_TPREL_G0_NC:
    writeSMovWImm(loc, val);
    break;
  case R_AARCH64_MOVW_PREL_G1:
  case R_AARCH64_MOVW_SABS_G1:
  case R_AARCH64_TLSLE_MOVW_TPREL_G1:
    checkInt(ctx, loc, val, 33, rel);
    [[fallthrough]];
  case R_AARCH64_MOVW_PREL_G1_NC:
  case R_AARCH64_TLSLE_MOVW_TPREL_G1_NC:
    writeSMovWImm(loc, val >> 16);
    break;
  case R_AARCH64_MOVW_PREL_G2:
  case R_AARCH64_MOVW_SABS_G2:
  case R_AARCH64_TLSLE_MOVW_TPREL_G2:
    checkInt(ctx, loc, val, 49, rel);
    [[fallthrough]];
  case R_AARCH64_MOVW_PREL_G2_NC:
    writeSMovWImm(loc, val >> 32);
    break;
  case R_AARCH64_MOVW_PREL_G3:
    writeSMovWImm(loc, val >> 48);
    break;
  case R_AARCH64_TSTBR14:
    checkInt(ctx, loc, val, 16, rel);
    writeMaskedBits32le(loc, (val & 0xFFFC) << 3, 0xFFFC << 3);
    break;
  case R_AARCH64_TLSLE_ADD_TPREL_HI12:
    checkUInt(ctx, loc, val, 24, rel);
    if (ctx.arg.relax && (val >> 12) == 0) {
      uint32_t inst = read32le(loc);
      // The W-form zero-extends Xd, so only the X-form is a nop.
      if ((inst & (1u << 31)) && (inst & 0x1f) == ((inst >> 5) & 0x1f)) {
        write32le(loc, 0xd503201f); // nop
        break;
      }
    }
    write32Imm12(loc, val >> 12);
    break;
  case R_AARCH64_TLSLE_ADD_TPREL_LO12:
    checkUInt(ctx, loc, val, 12, rel);
    write32Imm12(loc, val);
    break;
  case R_AARCH64_TLSLE_ADD_TPREL_LO12_NC:
  case R_AARCH64_TLSDESC_ADD_LO12:
  case R_AARCH64_AUTH_TLSDESC_ADD_LO12:
    write32Imm12(loc, val);
    break;
  case R_AARCH64_TLSDESC:
    // For R_AARCH64_TLSDESC the addend is stored in the second 64-bit word.
    write64(ctx, loc + 8, val);
    break;
  default:
    llvm_unreachable("unknown relocation");
  }
}

void AArch64::relaxAuthTlsDescForNonPreemptibleUndefined(
    uint8_t *loc, const Relocation &rel) const {
  // AUTH TLSDESC relocations are in the form:
  //   adrp x0, :tlsdesc_auth:v             [R_AARCH64_AUTH_TLSDESC_ADR_PAGE21]
  //   ldr  x16, [x0, :tlsdesc_auth_lo12:v] [R_AARCH64_AUTH_TLSDESC_LD64_LO12]
  //   add  x0, x0, :tlsdesc_auth_lo12:v    [R_AARCH64_AUTH_TLSDESC_ADD_LO12]
  //   .tlsauthdesccall v                   [R_AARCH64_AUTH_TLSDESC_CALL]
  //   blraa x16, x0
  // And it can optimized to:
  //   mrs  x0, tpidr_el0
  //   neg  x0, x0
  //   nop
  //   nop

  switch (rel.type) {
  case R_AARCH64_AUTH_TLSDESC_ADR_PAGE21:
    write32le(loc, 0xd53bd040); // mrs x0, tpidr_el0
    return;
  case R_AARCH64_AUTH_TLSDESC_LD64_LO12:
    write32le(loc, 0xcb0003e0); // neg x0, x0
    return;
  case R_AARCH64_AUTH_TLSDESC_ADD_LO12:
  case R_AARCH64_AUTH_TLSDESC_CALL:
    write32le(loc, 0xd503201f); // nop
    return;
  default:
    llvm_unreachable("unsupported relocation for non-preemptible undefined "
                     "AUTH TLSDESC relaxation");
  }
}

void AArch64::relaxTlsGdToLe(uint8_t *loc, const Relocation &rel,
                             uint64_t val) const {
  // TLSDESC Global-Dynamic relocation are in the form:
  //   adrp    x0, :tlsdesc:v             [R_AARCH64_TLSDESC_ADR_PAGE21]
  //   ldr     x1, [x0, #:tlsdesc_lo12:v  [R_AARCH64_TLSDESC_LD64_LO12]
  //   add     x0, x0, :tlsdesc_los:v     [R_AARCH64_TLSDESC_ADD_LO12]
  //   .tlsdesccall                       [R_AARCH64_TLSDESC_CALL]
  //   blr     x1
  // And it can optimized to:
  //   movz    x0, #0x0, lsl #16
  //   movk    x0, #0x10
  //   nop
  //   nop
  checkUInt(ctx, loc, val, 32, rel);

  switch (rel.type) {
  case R_AARCH64_TLSDESC_ADD_LO12:
  case R_AARCH64_TLSDESC_CALL:
    write32le(loc, 0xd503201f); // nop
    return;
  case R_AARCH64_TLSDESC_ADR_PAGE21:
    write32le(loc, 0xd2a00000 | (((val >> 16) & 0xffff) << 5)); // movz
    return;
  case R_AARCH64_TLSDESC_LD64_LO12:
    write32le(loc, 0xf2800000 | ((val & 0xffff) << 5)); // movk
    return;
  default:
    llvm_unreachable("unsupported relocation for TLS GD to LE relaxation");
  }
}

void AArch64::relaxTlsGdToIe(uint8_t *loc, const Relocation &rel,
                             uint64_t val) const {
  // TLSDESC Global-Dynamic relocation are in the form:
  //   adrp    x0, :tlsdesc:v             [R_AARCH64_TLSDESC_ADR_PAGE21]
  //   ldr     x1, [x0, #:tlsdesc_lo12:v  [R_AARCH64_TLSDESC_LD64_LO12]
  //   add     x0, x0, :tlsdesc_los:v     [R_AARCH64_TLSDESC_ADD_LO12]
  //   .tlsdesccall                       [R_AARCH64_TLSDESC_CALL]
  //   blr     x1
  // And it can optimized to:
  //   adrp    x0, :gottprel:v
  //   ldr     x0, [x0, :gottprel_lo12:v]
  //   nop
  //   nop

  switch (rel.type) {
  case R_AARCH64_TLSDESC_ADD_LO12:
  case R_AARCH64_TLSDESC_CALL:
    write32le(loc, 0xd503201f); // nop
    break;
  case R_AARCH64_TLSDESC_ADR_PAGE21:
    write32le(loc, 0x90000000); // adrp
    relocateNoSym(loc, R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21, val);
    break;
  case R_AARCH64_TLSDESC_LD64_LO12:
    write32le(loc, 0xf9400000); // ldr
    relocateNoSym(loc, R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC, val);
    break;
  default:
    llvm_unreachable("unsupported relocation for TLS GD to IE relaxation");
  }
}

void AArch64::relaxTlsIeToLe(uint8_t *loc, const Relocation &rel,
                             uint64_t val) const {
  checkUInt(ctx, loc, val, 32, rel);

  if (rel.type == R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21) {
    // Generate MOVZ.
    uint32_t regNo = read32le(loc) & 0x1f;
    write32le(loc, (0xd2a00000 | regNo) | (((val >> 16) & 0xffff) << 5));
    return;
  }
  if (rel.type == R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC) {
    // Generate MOVK.
    uint32_t regNo = read32le(loc) & 0x1f;
    write32le(loc, (0xf2800000 | regNo) | ((val & 0xffff) << 5));
    return;
  }
  llvm_unreachable("invalid relocation for TLS IE to LE relaxation");
}

AArch64Relaxer::AArch64Relaxer(Ctx &ctx, ArrayRef<Relocation> relocs,
                               uint64_t secAddr, uint8_t *buf)
    : ctx(ctx) {
  if (!ctx.arg.relax)
    return;
  // For a given symbol R_AARCH64_ADR_GOT_PAGE and R_AARCH64_LD64_GOT_LO12_NC
  // relaxation is all-or-nothing. We can't relax only some of them, as there
  // may be a jump destination between the two relocations.
  size_t i = 0;
  const size_t size = relocs.size();
  for (; i != size; ++i) {
    if (relocs[i].type == R_AARCH64_ADR_GOT_PAGE) {
      if (i + 1 < size && relocs[i + 1].type == R_AARCH64_LD64_GOT_LO12_NC &&
          !unsafeToRelaxAdrpLdr.contains(relocs[i].sym) &&
          isLegalAdrpLdrRelaxationCandidate(relocs[i], relocs[i + 1], secAddr,
                                            buf)) {
        ++i;
        continue;
      }
      unsafeToRelaxAdrpLdr.insert(relocs[i].sym);
    } else if (relocs[i].type == R_AARCH64_LD64_GOT_LO12_NC) {
      unsafeToRelaxAdrpLdr.insert(relocs[i].sym);
    }
  }
}

bool AArch64Relaxer::tryRelaxAdrpAdd(const Relocation &adrpRel,
                                     const Relocation &addRel, uint64_t secAddr,
                                     uint8_t *buf) const {
  // When the address of sym is within the range of ADR then
  // we may relax
  // ADRP xn, sym
  // ADD  xn, xn, :lo12: sym
  // to
  // NOP
  // ADR xn, sym
  if (!ctx.arg.relax || addRel.type != R_AARCH64_ADD_ABS_LO12_NC)
    return false;
  // Check if the relocations apply to consecutive instructions.
  if (adrpRel.offset + 4 != addRel.offset)
    return false;
  if (adrpRel.sym != addRel.sym)
    return false;
  if (adrpRel.addend != 0 || addRel.addend != 0)
    return false;

  uint32_t adrpInstr = read32le(buf + adrpRel.offset);
  uint32_t addInstr = read32le(buf + addRel.offset);
  // Check if the first instruction is ADRP and the second instruction is ADD.
  if ((adrpInstr & 0x9f000000) != 0x90000000 ||
      (addInstr & 0xffc00000) != 0x91000000)
    return false;
  uint32_t adrpDestReg = adrpInstr & 0x1f;
  uint32_t addDestReg = addInstr & 0x1f;
  uint32_t addSrcReg = (addInstr >> 5) & 0x1f;
  if (adrpDestReg != addDestReg || adrpDestReg != addSrcReg)
    return false;

  Symbol &sym = *adrpRel.sym;
  // Check if the address difference is within 1MiB range.
  int64_t val = sym.getVA(ctx) - (secAddr + addRel.offset);
  if (val < -1024 * 1024 || val >= 1024 * 1024)
    return false;

  Relocation adrRel = {R_ABS, R_AARCH64_ADR_PREL_LO21, addRel.offset,
                       /*addend=*/0, &sym};
  // nop
  write32le(buf + adrpRel.offset, 0xd503201f);
  // adr x_<dest_reg>
  write32le(buf + adrRel.offset, 0x10000000 | adrpDestReg);
  ctx.target->relocate(buf + adrRel.offset, adrRel, val);
  return true;
}

bool AArch64Relaxer::isLegalAdrpLdrRelaxationCandidate(
    const Relocation &adrpRel, const Relocation &ldrRel, uint64_t secAddr,
    uint8_t *buf) const {
  // Check if the relocations apply to consecutive instructions.
  if (adrpRel.offset + 4 != ldrRel.offset)
    return false;
  // Check if the relocations reference the same symbol and
  // skip undefined, preemptible and STT_GNU_IFUNC symbols.
  if (!adrpRel.sym || adrpRel.sym != ldrRel.sym || !adrpRel.sym->isDefined() ||
      adrpRel.sym->isPreemptible || adrpRel.sym->isGnuIFunc() ||
      isDlsSymbol(*adrpRel.sym))
    return false;
  // Check if the addends of the both relocations are zero.
  if (adrpRel.addend != 0 || ldrRel.addend != 0)
    return false;
  uint32_t adrpInstr = read32le(buf + adrpRel.offset);
  uint32_t ldrInstr = read32le(buf + ldrRel.offset);
  // Check if the first instruction is ADRP and the second instruction is LDR.
  if ((adrpInstr & 0x9f000000) != 0x90000000 ||
      (ldrInstr & 0x3b000000) != 0x39000000)
    return false;
  // Check the value of the sf bit.
  if (!(ldrInstr >> 31))
    return false;
  uint32_t adrpDestReg = adrpInstr & 0x1f;
  uint32_t ldrDestReg = ldrInstr & 0x1f;
  uint32_t ldrSrcReg = (ldrInstr >> 5) & 0x1f;
  // Check if ADPR and LDR use the same register.
  if (adrpDestReg != ldrDestReg || adrpDestReg != ldrSrcReg)
    return false;

  Symbol &sym = *adrpRel.sym;
  // GOT references to absolute symbols can't be relaxed to use ADRP/ADD in
  // position-independent code because these instructions produce a relative
  // address.
  if (ctx.arg.isPic && !cast<Defined>(sym).section)
    return false;
  // Check if the address difference is within 4GB range.
  int64_t val =
      getAArch64Page(sym.getVA(ctx)) - getAArch64Page(secAddr + adrpRel.offset);
  if (val != llvm::SignExtend64(val, 33))
    return false;

  return true;
}

bool AArch64Relaxer::tryRelaxAdrpLdr(const Relocation &adrpRel,
                                     const Relocation &ldrRel, uint64_t secAddr,
                                     uint8_t *buf) const {
  // When the definition of sym is not preemptible then we may
  // be able to relax
  // ADRP xn, :got: sym
  // LDR xn, [ xn :got_lo12: sym]
  // to
  // ADRP xn, sym
  // ADD xn, xn, :lo_12: sym

  if (!ctx.arg.relax || adrpRel.type != R_AARCH64_ADR_GOT_PAGE ||
      ldrRel.type != R_AARCH64_LD64_GOT_LO12_NC)
    return false;

  Symbol *sym = adrpRel.sym;
  if (unsafeToRelaxAdrpLdr.contains(sym))
    return false;

  assert(isLegalAdrpLdrRelaxationCandidate(adrpRel, ldrRel, secAddr, buf) &&
         "Should have been marked as unsafe");

  uint32_t adrpInstr = read32le(buf + adrpRel.offset);
  uint32_t adrpDestReg = adrpInstr & 0x1f;
  Relocation adrpSymRel = {RE_AARCH64_PAGE_PC, R_AARCH64_ADR_PREL_PG_HI21,
                           adrpRel.offset, /*addend=*/0, sym};
  Relocation addRel = {R_ABS, R_AARCH64_ADD_ABS_LO12_NC, ldrRel.offset,
                       /*addend=*/0, sym};

  // adrp x_<dest_reg>
  write32le(buf + adrpSymRel.offset, 0x90000000 | adrpDestReg);
  // add x_<dest reg>, x_<dest reg>
  write32le(buf + addRel.offset, 0x91000000 | adrpDestReg | (adrpDestReg << 5));

  ctx.target->relocate(
      buf + adrpSymRel.offset, adrpSymRel,
      SignExtend64(getAArch64Page(sym->getVA(ctx)) -
                       getAArch64Page(secAddr + adrpSymRel.offset),
                   64));
  ctx.target->relocate(buf + addRel.offset, addRel,
                       SignExtend64(sym->getVA(ctx), 64));
  tryRelaxAdrpAdd(adrpSymRel, addRel, secAddr, buf);
  return true;
}

// Tagged symbols have upper address bits that are added by the dynamic loader,
// and thus need the full 64-bit GOT entry. Do not relax such symbols.
static bool needsGotForMemtag(const Relocation &rel) {
  return rel.sym->isTagged() && needsGot(rel.expr);
}

static void applyAArch64PatchDlsRelax(Ctx &ctx, InputSection &sec,
                                      uint8_t *buf);

void AArch64::relocateAlloc(InputSection &sec, uint8_t *buf) const {
  uint64_t secAddr = sec.getOutputSection()->addr + sec.outSecOff;
  const ArrayRef<Relocation> relocs = sec.relocs();
  AArch64Relaxer relaxer(ctx, relocs, secAddr, buf);
  for (size_t i = 0, size = relocs.size(); i != size; ++i) {
    const Relocation &rel = relocs[i];
    if (rel.expr == R_NONE) // See finalizeAddressDependentContent()
      continue;
    uint8_t *loc = buf + rel.offset;
    const uint64_t val = sec.getRelocTargetVA(ctx, rel, secAddr + rel.offset);

    if (needsGotForMemtag(rel)) {
      relocate(loc, rel, val);
      continue;
    }

    switch (rel.type) {
    case R_AARCH64_ADR_GOT_PAGE:
      if (i + 1 < size &&
          relaxer.tryRelaxAdrpLdr(rel, relocs[i + 1], secAddr, buf)) {
        ++i;
        continue;
      }
      break;
    case R_AARCH64_ADR_PREL_PG_HI21:
      if (i + 1 < size &&
          relaxer.tryRelaxAdrpAdd(rel, relocs[i + 1], secAddr, buf)) {
        ++i;
        continue;
      }
      break;

    case R_AARCH64_TLSDESC_ADR_PAGE21:
    case R_AARCH64_TLSDESC_LD64_LO12:
    case R_AARCH64_TLSDESC_ADD_LO12:
    case R_AARCH64_TLSDESC_CALL:
      if (rel.expr == R_TPREL)
        relaxTlsGdToLe(loc, rel, val);
      else if (rel.expr == RE_AARCH64_GOT_PAGE_PC || rel.expr == R_GOT)
        relaxTlsGdToIe(loc, rel, val);
      else
        relocate(loc, rel, val);
      continue;
    case R_AARCH64_AUTH_TLSDESC_ADR_PAGE21:
    case R_AARCH64_AUTH_TLSDESC_LD64_LO12:
    case R_AARCH64_AUTH_TLSDESC_ADD_LO12:
    case R_AARCH64_AUTH_TLSDESC_CALL:
      if (rel.expr == R_TPREL)
        relaxAuthTlsDescForNonPreemptibleUndefined(loc, rel);
      else
        relocate(loc, rel, val);
      continue;
    case R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21:
    case R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC:
      if (rel.expr == R_TPREL)
        relaxTlsIeToLe(loc, rel, val);
      else
        relocate(loc, rel, val);
      continue;
    default:
      break;
    }

    relocate(loc, rel, val);
  }
  // Apply DLS relaxation after standard relocations so unrelaxed/anchor ADRP
  // instructions have already been relocated, and then patch any instructions
  // relocated into synthetic .text.patch thunks by Cortex-A53 erratum 843419.
  if (ctx.dlsRelax) {
    applyDlsRelaxations(ctx, sec, buf);
    applyAArch64PatchDlsRelax(ctx, sec, buf);
  }
}

// AArch64 Dynamically Linked Storage (DLS) GOT relaxation.
//
// Producers emit local `.L` marker symbols linking a GOT load root to its
// dependent 12-bit offset users. Two root forms are supported:
//
// 1. Two-level `ADRP` + `LDR` (unsigned immediate):
//   .Ldls_got_page*:
//     adrp Xpage, :got:target                   // R_AARCH64_ADR_GOT_PAGE
//   .Ldls_got_load*:
//     ldr  Xptr, [Xpage, :dls_got_lo12:.Ldls_got_page*]
//                                               // R_AARCH64_DLS_GOT_LO12
//     ...
//     ldr/str Rt, [Xptr, :dls_lo12:.Ldls_got_load* + off]
//                                               // R_AARCH64_DLS_LDST12
//     add     Xd, Xptr, :dls_lo12:.Ldls_got_load* + off
//                                               // R_AARCH64_DLS_ADD12
//
// 2. Single-level literal `LDR` (tiny code model):
//   .Ldls_got_load*:
//     ldr  Xptr, :got:target                    // R_AARCH64_GOT_LD_PREL19
//     ldr/str Rt, [Xptr, :dls_lo12:.Ldls_got_load* + off]
//     add     Xd, Xptr, :dls_lo12:.Ldls_got_load* + off
//
// Multiple GOT loads may share one `.Ldls_got_page*` ADRP, and each load may
// feed multiple dependent unsigned-immediate load/store or unshifted ADD users
// (or a single materialized self-ADD when the loaded pointer escapes).
// Literal-LDR trees are identified by `tree.rootReg == 31` (since valid ADRP
// roots never target XZR).
//
// Depending on the target symbol and link mode, DlsRelax assigns each tree one
// of three modes:
//   - UnrelaxedGot: Keep GOT[target] with delta = 0.
//   - DlsAnchor: Share a synthesized GOT[anchor_k] across nearby SHF_DLS
//     symbols and fold delta = off(target) - off(anchor_k) into each dependent
//     instruction. The anchor search spans up to 4095 * 16 bytes (~64 KiB, the
//     maximum 128-bit scaled unsigned immediate), while per-use checks enforce
//     each instruction's actual access scale (4095 bytes unscaled for ADD and
//     byte accesses, up to 4095 * 16 for 128-bit SIMD accesses).
//   - NonDlsZeroGot: Eliminate the GOT entry for non-SHF_DLS local definitions
//     by folding `ADRP + LDR` onto a rewritten ADRP at the load site (primary)
//     or `adrp + add` (secondary fallback), or folding literal `LDR` directly
//     to `adr` (within +-1 MiB) or `adrp` (direct page folding).
//
// DlsDepUse::targetInfo stores the log2 byte access scale (0..4 for 1/2/4/8/16
// byte R_AARCH64_DLS_LDST12 instructions, and 0 for R_AARCH64_DLS_ADD12).
namespace {
// Returns the 4 KiB page base address used by AArch64 ADRP instructions.
uint64_t dlsGetAArch64Page(uint64_t p) { return p & ~uint64_t(0xfff); }

// Literal R_AARCH64_GOT_LD_PREL19 trees store sentinel rootReg == 31 because
// valid ADRP roots never target XZR (register 31).
bool isLiteralGotLoadTree(const DlsGroupTree &tree) {
  return tree.rootReg == 31;
}

// Writes a 12-bit unsigned immediate into bits [21:10] (imm12) of an AArch64
// ADD (immediate) or unsigned-immediate LDR/STR instruction.
void writeAArch64Imm12(uint8_t *loc, uint64_t imm12) {
  uint32_t insn = read32le(loc) & ~(uint32_t(0xfff) << 10);
  write32le(loc, insn | ((uint32_t(imm12) & 0xfff) << 10));
}

// Writes a 21-bit signed immediate into an AArch64 ADR or ADRP instruction's
// split immediate fields: immlo in bits [30:29] and immhi in bits [23:5].
void writeAArch64AdrImm(uint8_t *loc, uint64_t imm21) {
  uint32_t immLo = (imm21 & 0x3) << 29;
  uint32_t immHi = (imm21 & 0x1ffffc) << 3;
  uint32_t mask = (0x3u << 29) | (0x1ffffcu << 3);
  write32le(loc, (read32le(loc) & ~mask) | immLo | immHi);
}

// Validates that `insn` is an AArch64 unsigned-immediate load/store and
// extracts its log2 byte access scale into `scaleShiftOut` (0..4).
//
// Unsigned-immediate loads and stores have fixed bits [29:27]=111, [25:24]=01
// (mask 0x3b000000 == 0x39000000). The access width is determined by `size`
// (bits [31:30]), `V` (bit 26, SIMD/FP), and `opc` (bits [23:22]):
//   - Scalar or 8/16/32/64-bit SIMD/FP: scaleShift = size (0..3).
//   - 128-bit Q-register SIMD/FP: V=1, size=0, opc[1]=1 -> scaleShift = 4.
//   - Unallocated encodings (V=1, size!=0, opc[1]=1; or V=0, size>=2, opc=3)
//     are rejected.
bool decodeAArch64LdstScaleShift(Ctx &ctx, InputSection &sec, uint64_t off,
                                 uint32_t insn, uint8_t &scaleShiftOut) {
  if ((insn & 0x3b000000u) != 0x39000000u) {
    Err(ctx) << sec.getLocation(off)
             << ": R_AARCH64_DLS_LDST12 must be used on an unsigned-immediate "
                "load or store instruction";
    return false;
  }
  uint32_t size = insn >> 30;
  bool isSimd = (insn >> 26) & 1;
  uint32_t opc = (insn >> 22) & 3u;
  bool opc1 = (opc >> 1) & 1;
  if (isSimd && size != 0 && opc1) {
    Err(ctx) << sec.getLocation(off)
             << ": invalid SIMD load/store encoding for R_AARCH64_DLS_LDST12";
    return false;
  }
  if (!isSimd && size >= 2 && opc == 3) {
    Err(ctx) << sec.getLocation(off)
             << ": invalid scalar load/store encoding for R_AARCH64_DLS_LDST12";
    return false;
  }
  scaleShiftOut =
      (isSimd && size == 0 && opc1) ? 4 : static_cast<uint8_t>(size);
  return true;
}

class AArch64DlsRelaxHooks final : public DlsRelaxHooks {
public:
  // Maximum byte span reachable by any AArch64 unsigned-immediate load/store
  // (12-bit immediate scaled by 16 bytes for 128-bit Q-register accesses).
  // Tighter per-instruction limits are enforced in canDepUseDlsDelta.
  AArch64DlsRelaxHooks() { anchorMaxSpan = uint64_t(4095) * 16; }

  // Discovers and validates all DLS relaxation trees in `sec`.
  //
  // Performs three scans over `sec.relocs()`:
  //   1. Index R_AARCH64_ADR_GOT_PAGE and R_AARCH64_GOT_LD_PREL19 relocations
  //      by offset and record symbols with unmarked R_AARCH64_LD64_GOT_LO12_NC
  //      relocations in this section.
  //   2. Match R_AARCH64_DLS_GOT_LO12 loads to their root ADRP via the local
  //      `.L` page marker symbol, creating one DlsGroupTree per ADRP.
  //   3. Attach R_AARCH64_DLS_ADD12 and R_AARCH64_DLS_LDST12 dependent users to
  //      their parent R_AARCH64_DLS_GOT_LO12 or literal R_AARCH64_GOT_LD_PREL19
  //      load node via the local `.L` load marker symbol.
  void buildSectionGroups(Ctx &ctx, InputSection &sec, size_t secIdx,
                          DlsRelaxState &state) const override {
    MutableArrayRef<Relocation> relocs = sec.relocs();
    ArrayRef<uint8_t> data = sec.content();

    // Map ADRP and literal GOT-load offsets to relocation indices for O(1)
    // marker lookup, and track symbols that also have unmarked GOT_LO12
    // relocations in this section (an unmarked load could share the same ADRP
    // page register, making it unsafe to rewrite that ADRP).
    DenseMap<uint64_t, size_t> adrpRelAtOff;
    DenseMap<uint64_t, size_t> gotLdPrel19RelAtOff;
    DenseSet<const Symbol *> hasUnmarkedGotLo12;
    for (size_t i = 0, e = relocs.size(); i != e; ++i) {
      if (relocs[i].type == R_AARCH64_ADR_GOT_PAGE)
        adrpRelAtOff.try_emplace(relocs[i].offset, i);
      else if (relocs[i].type == R_AARCH64_GOT_LD_PREL19)
        gotLdPrel19RelAtOff.try_emplace(relocs[i].offset, i);
      else if (relocs[i].type == R_AARCH64_LD64_GOT_LO12_NC)
        hasUnmarkedGotLo12.insert(relocs[i].sym);
    }

    DenseMap<size_t, uint32_t> treeForAdrpIdx;
    DenseMap<uint64_t, std::pair<uint32_t, uint32_t>> loadNodeAtOff;

    // Pass 1: Resolve R_AARCH64_DLS_GOT_LO12 instructions to their root ADRP.
    for (size_t i = 0, e = relocs.size(); i != e; ++i) {
      Relocation &rel = relocs[i];
      if (rel.expr != R_DLS_RELAX || rel.type != R_AARCH64_DLS_GOT_LO12)
        continue;
      // Clear expr so the generic relocation loop does not process this slot;
      // applyGotOrAnchorGroup / applyNonDlsZeroGotGroup will patch it later.
      rel.expr = R_NONE;

      if (!ctx.arg.is64) {
        Err(ctx) << sec.getLocation(rel.offset)
                 << ": R_AARCH64_DLS_GOT_LO12 is not supported in ILP32";
        continue;
      }
      if (rel.offset + 4 > data.size()) {
        Err(ctx) << sec.getLocation(rel.offset)
                 << ": R_AARCH64_DLS_GOT_LO12 offset is out of bounds";
        continue;
      }
      if (rel.addend != 0) {
        Err(ctx) << sec.getLocation(rel.offset)
                 << ": R_AARCH64_DLS_GOT_LO12 must have zero addend";
        continue;
      }
      // Require 64-bit unsigned-immediate LDR Xt, [Xn, #imm]:
      // bits [31:22] = 1111100101 (0xf9400000).
      uint32_t ldrInsn = read32le(data.data() + rel.offset);
      if ((ldrInsn & 0xffc00000u) != 0xf9400000u) {
        Err(ctx) << sec.getLocation(rel.offset)
                 << ": R_AARCH64_DLS_GOT_LO12 must be used on a 64-bit "
                    "unsigned-immediate LDR instruction";
        continue;
      }

      auto *pageSym = dyn_cast_or_null<Defined>(rel.sym);
      if (!pageSym || !pageSym->isLocal() || pageSym->isSection() ||
          pageSym->section != &sec) {
        Err(ctx) << sec.getLocation(rel.offset)
                 << ": R_AARCH64_DLS_GOT_LO12 must reference a local marker "
                    "symbol in the same section";
        continue;
      }
      uint64_t pageOff = pageSym->value;
      auto adrpIt = adrpRelAtOff.find(pageOff);
      if (adrpIt == adrpRelAtOff.end() || pageOff + 4 > data.size()) {
        Err(ctx) << sec.getLocation(rel.offset)
                 << ": R_AARCH64_DLS_GOT_LO12 target '" << pageSym
                 << "' does not have an R_AARCH64_ADR_GOT_PAGE relocation";
        continue;
      }
      // Verify the target instruction is ADRP (bits [31]=1, [28:24]=10000,
      // mask 0x9f000000 == 0x90000000), neither Rd_page nor Rt_ldr is XZR/SP
      // (register 31), and LDR's base register Rn matches ADRP's Rd.
      uint32_t adrpInsn = read32le(data.data() + pageOff);
      uint8_t rdPage = adrpInsn & 0x1fu;
      uint8_t rnLdr = (ldrInsn >> 5) & 0x1fu;
      uint8_t rtLdr = ldrInsn & 0x1fu;
      if ((adrpInsn & 0x9f000000u) != 0x90000000u || rdPage == 31 ||
          rtLdr == 31 || rnLdr != rdPage) {
        Err(ctx) << sec.getLocation(rel.offset)
                 << ": R_AARCH64_DLS_GOT_LO12 base register does not match "
                    "target ADRP instruction";
        continue;
      }

      size_t adrpIdx = adrpIt->second;
      const Relocation &adrpRel = relocs[adrpIdx];
      auto [tIt, inserted] = treeForAdrpIdx.try_emplace(adrpIdx, 0);
      if (inserted) {
        uint32_t treeIdx = state.trees.size();
        tIt->second = treeIdx;

        DlsGroupTree tree;
        tree.sec = &sec;
        tree.secOrderIdx = secIdx;
        tree.rootRelocIdx = adrpIdx;
        tree.origRootExpr = adrpRel.expr;
        tree.target = adrpRel.sym;
        tree.gotAddend = adrpRel.addend;
        tree.rootReg = rdPage;
        tree.gotSym = adrpRel.sym;
        if (hasUnmarkedGotLo12.contains(adrpRel.sym))
          tree.eligible = false;

        state.trees.push_back(std::move(tree));
        state.secTrees[&sec].push_back(treeIdx);
      }

      uint32_t treeIdx = tIt->second;
      DlsGroupTree &tree = state.trees[treeIdx];
      uint32_t loadNodeIdx = tree.loads.size();
      DlsLoadNode load;
      load.labelOff = rel.offset;
      load.loadRelocIdx = i;
      load.origLoadExpr = R_NONE;
      load.rPtr = rtLdr;
      tree.loads.push_back(std::move(load));
      loadNodeAtOff.try_emplace(rel.offset, treeIdx, loadNodeIdx);
    }

    // Pass 2: Attach dependent R_AARCH64_DLS_ADD12 and R_AARCH64_DLS_LDST12
    // instructions to their parent GOT load node (either an
    // R_AARCH64_DLS_GOT_LO12 load or a literal R_AARCH64_GOT_LD_PREL19 load).
    for (size_t i = 0, e = relocs.size(); i != e; ++i) {
      Relocation &dep = relocs[i];
      if (dep.expr != R_DLS_RELAX)
        continue;
      dep.expr = R_NONE;

      if (!ctx.arg.is64) {
        Err(ctx) << sec.getLocation(dep.offset) << ": relocation " << dep.type
                 << " is not supported in ILP32";
        continue;
      }
      if (dep.offset + 4 > data.size()) {
        Err(ctx) << sec.getLocation(dep.offset) << ": relocation " << dep.type
                 << " offset is out of bounds";
        continue;
      }
      auto *loadSym = dyn_cast_or_null<Defined>(dep.sym);
      if (!loadSym || !loadSym->isLocal() || loadSym->isSection() ||
          loadSym->section != &sec) {
        Err(ctx) << sec.getLocation(dep.offset) << ": relocation " << dep.type
                 << " must reference a local marker symbol in the same section";
        continue;
      }
      auto lIt = loadNodeAtOff.find(loadSym->value);
      if (lIt == loadNodeAtOff.end()) {
        uint64_t loadOff = loadSym->value;
        auto litIt = gotLdPrel19RelAtOff.find(loadOff);
        if (litIt == gotLdPrel19RelAtOff.end() || loadOff + 4 > data.size()) {
          Err(ctx) << sec.getLocation(dep.offset) << ": relocation " << dep.type
                   << " target '" << loadSym
                   << "' does not have a valid R_AARCH64_DLS_GOT_LO12 or "
                      "R_AARCH64_GOT_LD_PREL19 load";
          continue;
        }
        // Validate 64-bit literal LDR Xt, label (bits [31:24] = 01011000,
        // 0x58000000) targeting a non-XZR register.
        uint32_t litInsn = read32le(data.data() + loadOff);
        uint8_t rtLit = litInsn & 0x1fu;
        if ((litInsn & 0xff000000u) != 0x58000000u || rtLit == 31) {
          Err(ctx) << sec.getLocation(dep.offset) << ": relocation " << dep.type
                   << " target '" << loadSym
                   << "' must be a 64-bit literal LDR instruction not "
                      "targeting XZR";
          continue;
        }
        size_t litIdx = litIt->second;
        const Relocation &litRel = relocs[litIdx];
        uint32_t treeIdx = state.trees.size();
        DlsGroupTree tree;
        tree.sec = &sec;
        tree.secOrderIdx = secIdx;
        tree.rootRelocIdx = litIdx;
        tree.origRootExpr = litRel.expr;
        tree.target = litRel.sym;
        tree.gotAddend = litRel.addend;
        tree.rootReg = 31;
        tree.gotSym = litRel.sym;

        DlsLoadNode load;
        load.labelOff = loadOff;
        load.loadRelocIdx = litIdx;
        load.origLoadExpr = litRel.expr;
        load.rPtr = rtLit;
        tree.loads.push_back(std::move(load));

        state.trees.push_back(std::move(tree));
        state.secTrees[&sec].push_back(treeIdx);
        lIt = loadNodeAtOff.try_emplace(loadOff, treeIdx, 0u).first;
      }
      if (!isInt<32>(dep.addend)) {
        Err(ctx) << sec.getLocation(dep.offset) << ": relocation " << dep.type
                 << " addend out of range: " << dep.addend;
        state.trees[lIt->second.first].valid = false;
        continue;
      }

      uint32_t insn = read32le(data.data() + dep.offset);
      uint8_t scaleShift = 0;
      if (dep.type == R_AARCH64_DLS_ADD12) {
        // Require unshifted ADD (immediate), 32-bit or 64-bit:
        // op=0, S=0, bits [28:24]=10001, sh=0 (mask 0x7fc00000 == 0x11000000).
        if ((insn & 0x7fc00000u) != 0x11000000u) {
          Err(ctx) << sec.getLocation(dep.offset)
                   << ": R_AARCH64_DLS_ADD12 must be used on an unshifted ADD "
                      "(immediate) instruction";
          state.trees[lIt->second.first].valid = false;
          continue;
        }
      } else if (dep.type == R_AARCH64_DLS_LDST12) {
        if (!decodeAArch64LdstScaleShift(ctx, sec, dep.offset, insn,
                                         scaleShift)) {
          state.trees[lIt->second.first].valid = false;
          continue;
        }
      }

      // Every dependent instruction must consume the exact register defined by
      // its parent GOT load as Rn (bits [9:5]); invalidate the tree on mismatch
      // so no partial rewrite is attempted.
      DlsGroupTree &tree = state.trees[lIt->second.first];
      uint8_t rn = (insn >> 5) & 0x1fu;
      if (rn != tree.loads[lIt->second.second].rPtr) {
        Err(ctx) << sec.getLocation(dep.offset) << ": relocation " << dep.type
                 << " base register does not match target GOT load destination";
        tree.valid = false;
        continue;
      }
      tree.loads[lIt->second.second].deps.push_back(
          {i, dep.type, dep.addend, scaleShift});
    }
  }

  // Pre-layout filter deciding whether a non-DLS tree is a plausible candidate
  // for zero-GOT PC-relative folding before final addresses are known.
  //
  // Negative addends are never encodable in unsigned 12-bit immediates. When a
  // load feeds multiple dependent uses, every addend must also fit in its own
  // 12-bit scaled field so the secondary `adrp + add` fallback remains viable;
  // a single-use load with a larger or unaligned addend is still allowed here
  // because primary folding can point ADRP directly at Page(target + addend)
  // and check alignment of the final VA in canFoldPrimary.
  bool canStaticallyFoldNonDls(const DlsGroupTree &tree) const override {
    for (const DlsLoadNode &load : tree.loads) {
      for (const DlsDepUse &dep : load.deps) {
        if (dep.addend < 0)
          return false;
        if (dep.type == R_AARCH64_DLS_ADD12) {
          if (uint64_t(dep.addend) > 4095 && load.deps.size() > 1)
            return false;
        } else if (dep.type == R_AARCH64_DLS_LDST12) {
          uint64_t scale = uint64_t(1) << dep.targetInfo;
          if ((uint64_t(dep.addend) % scale != 0 ||
               (uint64_t(dep.addend) >> dep.targetInfo) > 4095) &&
              load.deps.size() > 1)
            return false;
        }
      }
    }
    return true;
  }

  // Checks whether `dep.addend + delta` can be encoded in `dep`'s unsigned
  // 12-bit immediate field without overflow, misalignment, or range violation.
  // ADD uses an unscaled byte offset in [0, 4095]; LDST12 requires alignment to
  // `scale = 1 << scaleShift` (1/2/4/8/16 B) and `finalOff / scale <= 4095`.
  bool canDepUseDlsDelta(const DlsDepUse &dep, int64_t delta) const override {
    int64_t finalOff = 0;
    if (llvm::AddOverflow(dep.addend, delta, finalOff))
      return false;
    if (finalOff < 0)
      return false;
    if (dep.type == R_AARCH64_DLS_ADD12)
      return uint64_t(finalOff) <= 4095;
    if (dep.type == R_AARCH64_DLS_LDST12) {
      uint64_t scale = uint64_t(1) << dep.targetInfo;
      return (uint64_t(finalOff) % scale == 0) &&
             (uint64_t(finalOff) >> dep.targetInfo) <= 4095;
    }
    return false;
  }

  // Checks whether a non-DLS tree can use primary zero-GOT folding:
  //   - Root ADRP becomes `nop`.
  //   - Each GOT LDR becomes `adrp Rt, Page(target + dep0.addend)`.
  //   - Each dependent ADD/LDR/STR encodes `(target + dep.addend) & 0xfff`.
  //
  // Disabled under --fix-cortex-a53-843419 because synthesizing a new ADRP at
  // the LDR offset could create an erratum-843419 sequence after erratum
  // scanning, or execute from a .text.patch thunk at a different PC page.
  bool canFoldPrimary(Ctx &ctx, const DlsGroupTree &tree, uint64_t secAddr,
                      uint64_t targetVA) const {
    if (ctx.arg.fixCortexA53Errata843419)
      return false;
    ArrayRef<Relocation> relocs = tree.sec->relocs();
    for (const DlsLoadNode &load : tree.loads) {
      if (load.deps.empty())
        return false;
      uint64_t loadVA = secAddr + relocs[load.loadRelocIdx].offset;
      uint64_t commonPage = dlsGetAArch64Page(targetVA + load.deps[0].addend);
      // ADRP encodes a signed 21-bit page delta, covering [-4 GiB, +4 GiB)
      // (a signed 33-bit byte difference).
      int64_t pageDiff = static_cast<int64_t>(commonPage) -
                         static_cast<int64_t>(dlsGetAArch64Page(loadVA));
      if (!isInt<33>(pageDiff))
        return false;
      // Every dependent instruction under this load must land on `commonPage`
      // and have a page offset aligned to its load/store access width.
      for (const DlsDepUse &dep : load.deps) {
        uint64_t addr = targetVA + dep.addend;
        if (dlsGetAArch64Page(addr) != commonPage)
          return false;
        if (dep.type == R_AARCH64_DLS_LDST12) {
          uint64_t scale = uint64_t(1) << dep.targetInfo;
          if ((addr & 0xfffu) % scale != 0)
            return false;
        }
      }
    }
    return true;
  }

  // Checks whether a non-DLS tree can use the secondary zero-GOT fallback:
  //   - Root ADRP targets Page(target) in place (within signed 4 GiB range).
  //   - Each GOT LDR becomes `add Rt, Rd_page, #:lo12:target`.
  //   - Each dependent ADD/LDR/STR encodes its original `dep.addend` (delta 0).
  bool canFoldSecondary(const DlsGroupTree &tree, uint64_t secAddr,
                        uint64_t targetVA) const {
    uint64_t adrpOff = tree.sec->relocs()[tree.rootRelocIdx].offset;
    int64_t pageDiff =
        static_cast<int64_t>(dlsGetAArch64Page(targetVA)) -
        static_cast<int64_t>(dlsGetAArch64Page(secAddr + adrpOff));
    if (!isInt<33>(pageDiff))
      return false;
    return canTreeUseDlsDelta(*this, tree, 0);
  }

  // Checks whether a literal-LDR non-DLS tree can use direct ADR folding:
  //   - `LDR Xt, :got:target` becomes `ADR Xt, target` (within +-1 MiB).
  //   - Each dependent ADD/LDR/STR encodes its original `dep.addend` (delta 0).
  bool canFoldLiteralAdr(const DlsGroupTree &tree, uint64_t secAddr,
                         uint64_t targetVA) const {
    if (tree.loads.size() != 1)
      return false;
    uint64_t loadOff = tree.sec->relocs()[tree.rootRelocIdx].offset;
    int64_t diff = static_cast<int64_t>(targetVA) -
                   static_cast<int64_t>(secAddr + loadOff);
    if (!isInt<21>(diff))
      return false;
    return canTreeUseDlsDelta(*this, tree, 0);
  }

  // A non-DLS group can drop its GOT entry if PC-relative folding is in range
  // for the current layout: direct ADR or direct page (ADRP) folding for
  // literal-LDR trees, and primary ADRP or secondary `adrp + add` folding for
  // ADRP+LDR trees.
  bool canFoldNonDlsGroup(Ctx &ctx, const DlsGroupTree &tree, uint64_t secAddr,
                          uint64_t targetVA) const override {
    if (isLiteralGotLoadTree(tree))
      return canFoldLiteralAdr(tree, secAddr, targetVA) ||
             canFoldPrimary(ctx, tree, secAddr, targetVA);
    return canFoldPrimary(ctx, tree, secAddr, targetVA) ||
           canFoldSecondary(tree, secAddr, targetVA);
  }

  // Patches GOT-backed trees (`UnrelaxedGot` with delta = 0, or `DlsAnchor`
  // with `gotSym = anchor_k` and `delta = off(target) - off(anchor_k)`).
  // Root ADRP and literal GOT-load relocations were already relocated against
  // `gotSym` during standard relocation processing; here we patch each
  // R_AARCH64_DLS_GOT_LO12 load's page offset and fold `delta` into every
  // dependent ADD/LDR/STR.
  void applyGotOrAnchorGroup(Ctx &ctx, const DlsGroupTree &tree,
                             uint8_t *buf) const override {
    ArrayRef<Relocation> relocs = tree.sec->relocs();
    const bool isLiteral = isLiteralGotLoadTree(tree);
    uint64_t gotVA = isLiteral ? 0 : tree.gotSym->getGotVA(ctx);
    for (const DlsLoadNode &load : tree.loads) {
      // Skip literal-LDR roots (R_AARCH64_GOT_LD_PREL19 was already relocated
      // by relocateAlloc) and slots overwritten with a branch to a Cortex-A53
      // erratum 843419 thunk (patched in .text.patch by
      // applyAArch64PatchDlsRelax).
      if (!isLiteral && relocs[load.loadRelocIdx].type != R_AARCH64_JUMP26) {
        uint64_t loadOff = relocs[load.loadRelocIdx].offset;
        if ((gotVA & 7u) != 0)
          Err(ctx) << tree.sec->getLocation(loadOff)
                   << ": improperly aligned GOT entry for "
                      "R_AARCH64_DLS_GOT_LO12";
        writeAArch64Imm12(buf + loadOff, (gotVA & 0xfffu) >> 3);
      }

      for (const DlsDepUse &dep : load.deps) {
        if (relocs[dep.relocIdx].type == R_AARCH64_JUMP26)
          continue;
        uint64_t depOff = relocs[dep.relocIdx].offset;
        uint8_t *loc = buf + depOff;
        int64_t finalOff = 0;
        if (llvm::AddOverflow(dep.addend, tree.delta, finalOff)) {
          Err(ctx) << tree.sec->getLocation(depOff) << ": relocation "
                   << dep.type << " offset overflow";
          continue;
        }
        if (dep.type == R_AARCH64_DLS_ADD12) {
          if (finalOff < 0 || finalOff > 4095) {
            Err(ctx) << tree.sec->getLocation(depOff)
                     << ": relocation R_AARCH64_DLS_ADD12 out of range: "
                     << finalOff;
            continue;
          }
          // Fold a zero-offset 64-bit self-ADD (`add Xd, Xd, #0`, bits [31:22]
          // = 1001000100 == 0x91000000 and Rd == Rn) to `nop` (0xd503201f).
          // This eliminates the materialized ADD emitted for escaping pointers
          // when the target lands at delta 0 (unrelaxed or anchor base).
          uint32_t insn = read32le(loc);
          if (ctx.arg.relax && ctx.arg.zDlsRelax && finalOff == 0 &&
              (insn & 0xffc00000u) == 0x91000000u &&
              (insn & 0x1fu) == ((insn >> 5) & 0x1fu)) {
            write32le(loc, 0xd503201fu); // nop
            continue;
          }
          writeAArch64Imm12(loc, finalOff);
        } else {
          uint64_t scale = uint64_t(1) << dep.targetInfo;
          if (finalOff < 0 || (uint64_t(finalOff) % scale != 0) ||
              (uint64_t(finalOff) >> dep.targetInfo) > 4095) {
            Err(ctx) << tree.sec->getLocation(depOff)
                     << ": relocation R_AARCH64_DLS_LDST12 offset " << finalOff
                     << " is misaligned or out of range for access scale "
                     << scale;
            continue;
          }
          writeAArch64Imm12(loc, uint64_t(finalOff) >> dep.targetInfo);
        }
      }
    }
  }

  // Rewrites a `NonDlsZeroGot` tree to direct PC-relative addressing without
  // any GOT entry, preferring direct ADR over direct ADRP for literal-LDR
  // trees, and primary ADRP folding over secondary `adrp + add` for ADRP+LDR
  // trees.
  void applyNonDlsZeroGotGroup(Ctx &ctx, const DlsGroupTree &tree,
                               uint64_t secAddr, uint8_t *buf) const override {
    ArrayRef<Relocation> relocs = tree.sec->relocs();
    uint64_t targetVA = tree.target->getVA(ctx, 0);
    if (isLiteralGotLoadTree(tree)) {
      const DlsLoadNode &load = tree.loads[0];
      uint64_t loadOff = relocs[tree.rootRelocIdx].offset;
      if (canFoldLiteralAdr(tree, secAddr, targetVA)) {
        // Direct ADR folding: rewrite `ldr Xt, :got:target` to `adr Xt, target`
        // and resolve dependent instructions with raw `dep.addend` (delta 0).
        int64_t diff = static_cast<int64_t>(targetVA) -
                       static_cast<int64_t>(secAddr + loadOff);
        write32le(buf + loadOff, 0x10000000u | load.rPtr); // adr Rt, ...
        writeAArch64AdrImm(buf + loadOff, uint64_t(diff));
        for (const DlsDepUse &dep : load.deps) {
          if (relocs[dep.relocIdx].type == R_AARCH64_JUMP26)
            continue;
          uint64_t depOff = relocs[dep.relocIdx].offset;
          uint8_t *loc = buf + depOff;
          int64_t finalOff = dep.addend;
          if (dep.type == R_AARCH64_DLS_ADD12) {
            uint32_t insn = read32le(loc);
            if (finalOff == 0 && (insn & 0xffc00000u) == 0x91000000u &&
                (insn & 0x1fu) == ((insn >> 5) & 0x1fu)) {
              write32le(loc, 0xd503201fu); // nop
              continue;
            }
            writeAArch64Imm12(loc, finalOff);
          } else {
            writeAArch64Imm12(loc, uint64_t(finalOff) >> dep.targetInfo);
          }
        }
        return;
      }
      if (!canFoldPrimary(ctx, tree, secAddr, targetVA)) {
        Err(ctx) << tree.sec->getLocation(loadOff)
                 << ": DLS non-DLS PC-relative relaxation out of range for '"
                 << tree.target << "'; link with -z nodls-relax";
        return;
      }
      // Direct page folding: rewrite `ldr Xt, :got:target` to
      // `adrp Xt, Page(target + dep0.addend)` and fold `(target + dep.addend) &
      // 0xfff` into each dependent instruction.
      uint64_t commonPage = dlsGetAArch64Page(targetVA + load.deps[0].addend);
      int64_t pageDiff =
          static_cast<int64_t>(commonPage) -
          static_cast<int64_t>(dlsGetAArch64Page(secAddr + loadOff));
      write32le(buf + loadOff, 0x90000000u | load.rPtr); // adrp Rt, ...
      writeAArch64AdrImm(buf + loadOff, uint64_t(pageDiff >> 12));
      for (const DlsDepUse &dep : load.deps) {
        uint64_t depOff = relocs[dep.relocIdx].offset;
        uint8_t *loc = buf + depOff;
        uint64_t lo12 = (targetVA + dep.addend) & 0xfffu;
        if (dep.type == R_AARCH64_DLS_ADD12) {
          uint32_t insn = read32le(loc);
          if (lo12 == 0 && (insn & 0xffc00000u) == 0x91000000u &&
              (insn & 0x1fu) == ((insn >> 5) & 0x1fu)) {
            write32le(loc, 0xd503201fu); // nop
            continue;
          }
          writeAArch64Imm12(loc, lo12);
        } else {
          writeAArch64Imm12(loc, lo12 >> dep.targetInfo);
        }
      }
      return;
    }

    bool usePrimary = canFoldPrimary(ctx, tree, secAddr, targetVA);
    if (!usePrimary && !canFoldSecondary(tree, secAddr, targetVA)) {
      Err(ctx) << tree.sec->getLocation(relocs[tree.rootRelocIdx].offset)
               << ": DLS non-DLS PC-relative relaxation out of range for '"
               << tree.target << "'; link with -z nodls-relax";
      return;
    }
    uint64_t pageOff = relocs[tree.rootRelocIdx].offset;
    if (usePrimary) {
      // Primary folding: eliminate the original ADRP (`nop`), rewrite each GOT
      // LDR into `adrp Rt, Page(target + dep0.addend)`, and fold the 12-bit
      // page offset of `target + dep.addend` directly into each dependent use.
      write32le(buf + pageOff, 0xd503201fu); // nop
      for (const DlsLoadNode &load : tree.loads) {
        uint64_t loadOff = relocs[load.loadRelocIdx].offset;
        uint64_t commonPage = dlsGetAArch64Page(targetVA + load.deps[0].addend);
        int64_t pageDiff =
            static_cast<int64_t>(commonPage) -
            static_cast<int64_t>(dlsGetAArch64Page(secAddr + loadOff));
        write32le(buf + loadOff, 0x90000000u | load.rPtr); // adrp Rt, ...
        writeAArch64AdrImm(buf + loadOff, uint64_t(pageDiff >> 12));

        for (const DlsDepUse &dep : load.deps) {
          uint64_t depOff = relocs[dep.relocIdx].offset;
          uint8_t *loc = buf + depOff;
          uint64_t lo12 = (targetVA + dep.addend) & 0xfffu;
          if (dep.type == R_AARCH64_DLS_ADD12) {
            // Fold zero-offset 64-bit self-ADD (when target + addend is page
            // aligned) to `nop`.
            uint32_t insn = read32le(loc);
            if (lo12 == 0 && (insn & 0xffc00000u) == 0x91000000u &&
                (insn & 0x1fu) == ((insn >> 5) & 0x1fu)) {
              write32le(loc, 0xd503201fu); // nop
              continue;
            }
            writeAArch64Imm12(loc, lo12);
          } else {
            writeAArch64Imm12(loc, lo12 >> dep.targetInfo);
          }
        }
      }
    } else {
      // Secondary fallback: keep ADRP at the page marker targeting Page(target)
      // and rewrite each GOT LDR at the load marker into 64-bit unshifted
      // `add Rt_load, Rd_page, #:lo12:target` (0x91000000), leaving each
      // dependent instruction with its original field offset (`dep.addend`).
      int64_t pageDiff =
          static_cast<int64_t>(dlsGetAArch64Page(targetVA)) -
          static_cast<int64_t>(dlsGetAArch64Page(secAddr + pageOff));
      write32le(buf + pageOff, 0x90000000u | tree.rootReg);
      writeAArch64AdrImm(buf + pageOff, uint64_t(pageDiff >> 12));

      uint32_t lo12 = targetVA & 0xfffu;
      for (const DlsLoadNode &load : tree.loads) {
        // Skip instructions moved to `.text.patch` by erratum 843419 patching;
        // applyAArch64PatchDlsRelax rewrites the relocated copy there.
        if (relocs[load.loadRelocIdx].type != R_AARCH64_JUMP26) {
          uint64_t loadOff = relocs[load.loadRelocIdx].offset;
          write32le(buf + loadOff, 0x91000000u | load.rPtr |
                                       (uint32_t(tree.rootReg) << 5) |
                                       (lo12 << 10));
        }
        for (const DlsDepUse &dep : load.deps) {
          if (relocs[dep.relocIdx].type == R_AARCH64_JUMP26)
            continue;
          uint64_t depOff = relocs[dep.relocIdx].offset;
          uint8_t *loc = buf + depOff;
          int64_t finalOff = dep.addend;
          if (dep.type == R_AARCH64_DLS_ADD12) {
            uint32_t insn = read32le(loc);
            if (finalOff == 0 && (insn & 0xffc00000u) == 0x91000000u &&
                (insn & 0x1fu) == ((insn >> 5) & 0x1fu)) {
              write32le(loc, 0xd503201fu); // nop
              continue;
            }
            writeAArch64Imm12(loc, finalOff);
          } else {
            writeAArch64Imm12(loc, uint64_t(finalOff) >> dep.targetInfo);
          }
        }
      }
    }
  }
};
} // namespace

// Applies DLS relaxations to instructions relocated into synthetic
// `.text.patch` sections by `--fix-cortex-a53-843419`.
//
// When the erratum pass moves an instruction out of its input section, it
// leaves an R_AARCH64_JUMP26 branch at the original offset (which
// applyGotOrAnchorGroup / applyNonDlsZeroGotGroup skip) and copies the
// instruction plus its DLS relocation into `.text.patch`. Each copied
// relocation still references the local marker symbol in the original section,
// letting us look up the owning DlsGroupTree and patch the moved instruction.
static void applyAArch64PatchDlsRelax(Ctx &ctx, InputSection &sec,
                                      uint8_t *buf) {
  DlsRelaxState *state = ctx.dlsRelax;
  if (!state || !isa<SyntheticSection>(sec) || sec.name() != ".text.patch")
    return;
  for (const Relocation &rel : sec.relocs()) {
    if (rel.type != R_AARCH64_DLS_GOT_LO12 &&
        rel.type != R_AARCH64_DLS_LDST12 && rel.type != R_AARCH64_DLS_ADD12)
      continue;
    auto *marker = dyn_cast_or_null<Defined>(rel.sym);
    if (!marker || !marker->section)
      continue;
    auto it = state->secTrees.find(marker->section);
    if (it == state->secTrees.end())
      continue;
    uint8_t *loc = buf + rel.offset;
    if (rel.type == R_AARCH64_DLS_GOT_LO12) {
      // Match the moved GOT LDR back to its tree via the root ADRP offset.
      // Primary non-DLS folding is disabled when erratum 843419 patching is
      // active, so NonDlsZeroGot always uses secondary `add Rt, Xpage, #lo12`.
      for (uint32_t treeIdx : it->second) {
        const DlsGroupTree &tree = state->trees[treeIdx];
        if (!tree.valid || isLiteralGotLoadTree(tree) ||
            tree.sec->relocs()[tree.rootRelocIdx].offset != marker->value)
          continue;
        if (tree.mode == DlsGroupMode::NonDlsZeroGot) {
          uint32_t rPtr = read32le(loc) & 0x1fu;
          uint32_t lo12 = tree.target->getVA(ctx, 0) & 0xfffu;
          write32le(loc, 0x91000000u | rPtr | (uint32_t(tree.rootReg) << 5) |
                             (lo12 << 10));
        } else {
          uint64_t gotVA = tree.gotSym->getGotVA(ctx);
          if ((gotVA & 7u) != 0)
            Err(ctx) << sec.getLocation(rel.offset)
                     << ": improperly aligned GOT entry for "
                        "R_AARCH64_DLS_GOT_LO12";
          writeAArch64Imm12(loc, (gotVA & 0xfffu) >> 3);
        }
        break;
      }
      continue;
    }
    // Dependent R_AARCH64_DLS_ADD12 / R_AARCH64_DLS_LDST12: locate the parent
    // load node by its load-marker offset, apply `tree.delta` for GOT or
    // anchor modes (or raw `rel.addend` for secondary NonDlsZeroGot), and
    // encode the final imm12.
    for (uint32_t treeIdx : it->second) {
      const DlsGroupTree &tree = state->trees[treeIdx];
      if (!tree.valid)
        continue;
      bool found = false;
      for (const DlsLoadNode &load : tree.loads) {
        if (load.labelOff != marker->value)
          continue;
        found = true;
        int64_t finalOff = rel.addend;
        if (tree.mode != DlsGroupMode::NonDlsZeroGot &&
            llvm::AddOverflow(rel.addend, tree.delta, finalOff)) {
          Err(ctx) << sec.getLocation(rel.offset) << ": relocation " << rel.type
                   << " offset overflow";
          break;
        }
        if (rel.type == R_AARCH64_DLS_ADD12) {
          if (finalOff < 0 || finalOff > 4095) {
            Err(ctx) << sec.getLocation(rel.offset)
                     << ": relocation R_AARCH64_DLS_ADD12 out of range: "
                     << finalOff;
            break;
          }
          writeAArch64Imm12(loc, finalOff);
        } else {
          uint8_t scaleShift = 0;
          if (!decodeAArch64LdstScaleShift(ctx, sec, rel.offset, read32le(loc),
                                           scaleShift))
            break;
          uint64_t scale = uint64_t(1) << scaleShift;
          if (finalOff < 0 || (uint64_t(finalOff) % scale != 0) ||
              (uint64_t(finalOff) >> scaleShift) > 4095) {
            Err(ctx) << sec.getLocation(rel.offset)
                     << ": relocation R_AARCH64_DLS_LDST12 offset " << finalOff
                     << " is misaligned or out of range for access scale "
                     << scale;
            break;
          }
          writeAArch64Imm12(loc, uint64_t(finalOff) >> scaleShift);
        }
        break;
      }
      if (found)
        break;
    }
  }
}

const DlsRelaxHooks *AArch64::getDlsRelaxHooks() const {
  static const AArch64DlsRelaxHooks hooks;
  return &hooks;
}

static std::optional<uint64_t> getControlTransferAddend(InputSection &is,
                                                        Relocation &r) {
  // Identify a control transfer relocation for the branch-to-branch
  // optimization. A "control transfer relocation" means a B or BL
  // target but it also includes relative vtable relocations for example.
  //
  // We require the relocation type to be JUMP26, CALL26 or PLT32. With a
  // relocation type of PLT32 the value may be assumed to be used for branching
  // directly to the symbol and the addend is only used to produce the relocated
  // value (hence the effective addend is always 0). This is because if a PLT is
  // needed the addend will be added to the address of the PLT, and it doesn't
  // make sense to branch into the middle of a PLT. For example, relative vtable
  // relocations use PLT32 and 0 or a positive value as the addend but still are
  // used to branch to the symbol.
  //
  // With JUMP26 or CALL26 the only reasonable interpretation of a non-zero
  // addend is that we are branching to symbol+addend so that becomes the
  // effective addend.
  if (r.type == R_AARCH64_PLT32)
    return 0;
  if (r.type == R_AARCH64_JUMP26 || r.type == R_AARCH64_CALL26)
    return r.addend;
  return std::nullopt;
}

static std::pair<Relocation *, uint64_t>
getBranchInfoAtTarget(InputSection &is, uint64_t offset) {
  auto *i = llvm::partition_point(
      is.relocations, [&](Relocation &r) { return r.offset < offset; });
  if (i != is.relocations.end() && i->offset == offset &&
      i->type == R_AARCH64_JUMP26) {
    return {i, i->addend};
  }
  return {nullptr, 0};
}

static void redirectControlTransferRelocations(Relocation &r1,
                                               const Relocation &r2) {
  r1.expr = r2.expr;
  r1.sym = r2.sym;
  // With PLT32 we must respect the original addend as that affects the value's
  // interpretation. With the other relocation types the original addend is
  // irrelevant because it referred to an offset within the original target
  // section so we overwrite it.
  if (r1.type == R_AARCH64_PLT32)
    r1.addend += r2.addend;
  else
    r1.addend = r2.addend;
}

void AArch64::applyBranchToBranchOpt() const {
  applyBranchToBranchOptImpl(ctx, getControlTransferAddend,
                             getBranchInfoAtTarget,
                             redirectControlTransferRelocations);
}

// AArch64 may use security features in variant PLT sequences. These are:
// Pointer Authentication (PAC), introduced in armv8.3-a and Branch Target
// Indicator (BTI) introduced in armv8.5-a. The additional instructions used
// in the variant Plt sequences are encoded in the Hint space so they can be
// deployed on older architectures, which treat the instructions as a nop.
// PAC and BTI can be combined leading to the following combinations:
// writePltHeader
// writePltHeaderBti (no PAC Header needed)
// writePlt
// writePltBti (BTI only)
// writePltPac (PAC only)
// writePltBtiPac (BTI and PAC)
//
// When PAC is enabled the dynamic loader encrypts the address that it places
// in the .got.plt using the pacia1716 instruction which encrypts the value in
// x17 using the modifier in x16. The static linker places autia1716 before the
// indirect branch to x17 to authenticate the address in x17 with the modifier
// in x16. This makes it more difficult for an attacker to modify the value in
// the .got.plt.
//
// When BTI is enabled all indirect branches must land on a bti instruction.
// The static linker must place a bti instruction at the start of any PLT entry
// that may be the target of an indirect branch. As the PLT entries call the
// lazy resolver indirectly this must have a bti instruction at start. In
// general a bti instruction is not needed for a PLT entry as indirect calls
// are resolved to the function address and not the PLT entry for the function.
// There are a small number of cases where the PLT address can escape, such as
// taking the address of a function or ifunc via a non got-generating
// relocation, and a shared library refers to that symbol.
//
// We use the bti c variant of the instruction which permits indirect branches
// (br) via x16/x17 and indirect function calls (blr) via any register. The ABI
// guarantees that all indirect branches from code requiring BTI protection
// will go via x16/x17

namespace {
class AArch64BtiPac final : public AArch64 {
public:
  AArch64BtiPac(Ctx &);
  void writePltHeader(uint8_t *buf) const override;
  void writePlt(uint8_t *buf, const Symbol &sym,
                uint64_t pltEntryAddr) const override;

private:
  bool btiHeader; // bti instruction needed in PLT Header and Entry
  enum {
    PEK_NoAuth,
    PEK_AuthHint, // use autia1716 instr for authenticated branch in PLT entry
    PEK_Auth,     // use braa instr for authenticated branch in PLT entry
  } pacEntryKind;
};
} // namespace

AArch64BtiPac::AArch64BtiPac(Ctx &ctx) : AArch64(ctx) {
  btiHeader = (ctx.arg.andFeatures & GNU_PROPERTY_AARCH64_FEATURE_1_BTI);
  // A BTI (Branch Target Indicator) Plt Entry is only required if the
  // address of the PLT entry can be taken by the program, which permits an
  // indirect jump to the PLT entry. This can happen when the address
  // of the PLT entry for a function is canonicalised due to the address of
  // the function in an executable being taken by a shared library, or
  // non-preemptible ifunc referenced by non-GOT-generating, non-PLT-generating
  // relocations.
  // The PAC PLT entries require dynamic loader support and this isn't known
  // from properties in the objects, so we use the command line flag.
  // By default we only use hint-space instructions, but if we detect the
  // PAuthABI, which requires v8.3-A, we can use the non-hint space
  // instructions.

  if (ctx.arg.zPacPlt) {
    if (ctx.aarch64PauthAbiCoreInfo && ctx.aarch64PauthAbiCoreInfo->isValid())
      pacEntryKind = PEK_Auth;
    else
      pacEntryKind = PEK_AuthHint;
  } else {
    pacEntryKind = PEK_NoAuth;
  }

  if (btiHeader || (pacEntryKind != PEK_NoAuth)) {
    pltEntrySize = 24;
    ipltEntrySize = 24;
  }
}

void AArch64BtiPac::writePltHeader(uint8_t *buf) const {
  const uint8_t btiData[] = { 0x5f, 0x24, 0x03, 0xd5 }; // bti c
  const uint8_t pltData[] = {
      0xf0, 0x7b, 0xbf, 0xa9, // stp    x16, x30, [sp,#-16]!
      0x10, 0x00, 0x00, 0x90, // adrp   x16, Page(&(.got.plt[2]))
      0x11, 0x02, 0x40, 0xf9, // ldr    x17, [x16, Offset(&(.got.plt[2]))]
      0x10, 0x02, 0x00, 0x91, // add    x16, x16, Offset(&(.got.plt[2]))
      0x20, 0x02, 0x1f, 0xd6, // br     x17
      0x1f, 0x20, 0x03, 0xd5, // nop
      0x1f, 0x20, 0x03, 0xd5  // nop
  };
  const uint8_t nopData[] = { 0x1f, 0x20, 0x03, 0xd5 }; // nop

  uint64_t got = ctx.in.gotPlt->getVA();
  uint64_t plt = ctx.in.plt->getVA();

  if (btiHeader) {
    // PltHeader is called indirectly by plt[N]. Prefix pltData with a BTI C
    // instruction.
    memcpy(buf, btiData, sizeof(btiData));
    buf += sizeof(btiData);
    plt += sizeof(btiData);
  }
  memcpy(buf, pltData, sizeof(pltData));

  relocateNoSym(buf + 4, R_AARCH64_ADR_PREL_PG_HI21,
                getAArch64Page(got + 16) - getAArch64Page(plt + 4));
  relocateNoSym(buf + 8, R_AARCH64_LDST64_ABS_LO12_NC, got + 16);
  relocateNoSym(buf + 12, R_AARCH64_ADD_ABS_LO12_NC, got + 16);
  if (!btiHeader)
    // We didn't add the BTI c instruction so round out size with NOP.
    memcpy(buf + sizeof(pltData), nopData, sizeof(nopData));
}

void AArch64BtiPac::writePlt(uint8_t *buf, const Symbol &sym,
                             uint64_t pltEntryAddr) const {
  // The PLT entry is of the form:
  // [btiData] addrInst (pacBr | stdBr) [nopData]
  const uint8_t btiData[] = { 0x5f, 0x24, 0x03, 0xd5 }; // bti c
  const uint8_t addrInst[] = {
      0x10, 0x00, 0x00, 0x90,  // adrp x16, Page(&(.got.plt[n]))
      0x11, 0x02, 0x40, 0xf9,  // ldr  x17, [x16, Offset(&(.got.plt[n]))]
      0x10, 0x02, 0x00, 0x91   // add  x16, x16, Offset(&(.got.plt[n]))
  };
  const uint8_t pacHintBr[] = {
      0x9f, 0x21, 0x03, 0xd5, // autia1716
      0x20, 0x02, 0x1f, 0xd6  // br   x17
  };
  const uint8_t pacBr[] = {
      0x30, 0x0a, 0x1f, 0xd7, // braa x17, x16
      0x1f, 0x20, 0x03, 0xd5  // nop
  };
  const uint8_t stdBr[] = {
      0x20, 0x02, 0x1f, 0xd6,  // br   x17
      0x1f, 0x20, 0x03, 0xd5   // nop
  };
  const uint8_t nopData[] = { 0x1f, 0x20, 0x03, 0xd5 }; // nop

  // NEEDS_COPY indicates a non-ifunc canonical PLT entry whose address may
  // escape to shared objects. isInIplt indicates a non-preemptible ifunc. Its
  // address may escape if referenced by a direct relocation. If relative
  // vtables are used then if the vtable is in a shared object the offsets will
  // be to the PLT entry. The condition is conservative.
  bool hasBti = btiHeader &&
                (sym.hasFlag(NEEDS_COPY) || sym.isInIplt || sym.thunkAccessed);
  if (hasBti) {
    memcpy(buf, btiData, sizeof(btiData));
    buf += sizeof(btiData);
    pltEntryAddr += sizeof(btiData);
  }

  uint64_t gotPltEntryAddr = sym.getGotPltVA(ctx);
  memcpy(buf, addrInst, sizeof(addrInst));
  relocateNoSym(buf, R_AARCH64_ADR_PREL_PG_HI21,
                getAArch64Page(gotPltEntryAddr) - getAArch64Page(pltEntryAddr));
  relocateNoSym(buf + 4, R_AARCH64_LDST64_ABS_LO12_NC, gotPltEntryAddr);
  relocateNoSym(buf + 8, R_AARCH64_ADD_ABS_LO12_NC, gotPltEntryAddr);

  if (pacEntryKind != PEK_NoAuth)
    memcpy(buf + sizeof(addrInst),
           pacEntryKind == PEK_AuthHint ? pacHintBr : pacBr,
           sizeof(pacEntryKind == PEK_AuthHint ? pacHintBr : pacBr));
  else
    memcpy(buf + sizeof(addrInst), stdBr, sizeof(stdBr));
  if (!hasBti)
    // We didn't add the BTI c instruction so round out size with NOP.
    memcpy(buf + sizeof(addrInst) + sizeof(stdBr), nopData, sizeof(nopData));
}

static void
addTaggedSymbolReferences(Ctx &ctx, InputSection &sec,
                          DenseMap<Symbol *, unsigned> &referenceCount) {
  assert(sec.type == SHT_AARCH64_MEMTAG_GLOBALS_STATIC);

  if (sec.implicitAddends)
    ErrAlways(ctx)
        << "non-RELA relocations are not allowed with memtag globals";

  SmallVector<Elf_Rela, 0> storage;
  for (const auto &rel : sec.relas(storage)) {
    Symbol &sym = sec.file->getRelocTargetSym(rel);
    // Linker-synthesized symbols such as __executable_start may be referenced
    // as tagged in input objfiles, and we don't want them to be tagged. A
    // cheap way to exclude them is the type check, but their type is
    // STT_NOTYPE. In addition, this save us from checking untaggable symbols,
    // like functions or TLS symbols.
    if (sym.type != STT_OBJECT)
      continue;
    // STB_LOCAL symbols can't be referenced from outside the object file, and
    // thus don't need to be checked for references from other object files.
    if (sym.binding == STB_LOCAL) {
      if (isDlsSymbol(sym))
        Err(ctx) << "DLS symbol '" << &sym << "' cannot be MTE-tagged";
      else
        sym.setIsTagged(true);
      continue;
    }
    ++referenceCount[&sym];
  }
  sec.markDead();
}

// A tagged symbol must be denoted as being tagged by all references and the
// chosen definition. For simplicity, here, it must also be denoted as tagged
// for all definitions. Otherwise:
//
//  1. A tagged definition can be used by an untagged declaration, in which case
//     the untagged access may be PC-relative, causing a tag mismatch at
//     runtime.
//  2. An untagged definition can be used by a tagged declaration, where the
//     compiler has taken advantage of the increased alignment of the tagged
//     declaration, but the alignment at runtime is wrong, causing a fault.
//
// Ideally, this isn't a problem, as any TU that imports or exports tagged
// symbols should also be built with tagging. But, to handle these cases, we
// demote the symbol to be untagged.
void elf::createTaggedSymbols(Ctx &ctx) {
  assert(hasMemtag(ctx));

  // First, collect all symbols that are marked as tagged, and count how many
  // times they're marked as tagged.
  DenseMap<Symbol *, unsigned> taggedSymbolReferenceCount;
  for (InputFile *file : ctx.objectFiles) {
    if (file->kind() != InputFile::ObjKind)
      continue;
    for (InputSection *section : file->getSections()) {
      if (!section || section->type != SHT_AARCH64_MEMTAG_GLOBALS_STATIC ||
          section == ctx.discardedSec)
        continue;
      addTaggedSymbolReferences(ctx, *section, taggedSymbolReferenceCount);
    }
  }

  // Now, go through all the symbols. If the number of declarations +
  // definitions to a symbol exceeds the amount of times they're marked as
  // tagged, it means we have an objfile that uses the untagged variant of the
  // symbol.
  for (InputFile *file : ctx.objectFiles) {
    if (file->kind() != InputFile::BinaryKind &&
        file->kind() != InputFile::ObjKind)
      continue;

    for (Symbol *symbol : file->getSymbols()) {
      // See `addTaggedSymbolReferences` for more details.
      if (symbol->type != STT_OBJECT ||
          symbol->binding == STB_LOCAL)
        continue;
      auto it = taggedSymbolReferenceCount.find(symbol);
      if (it == taggedSymbolReferenceCount.end()) continue;
      unsigned &remainingAllowedTaggedRefs = it->second;
      if (remainingAllowedTaggedRefs == 0) {
        taggedSymbolReferenceCount.erase(it);
        continue;
      }
      --remainingAllowedTaggedRefs;
    }
  }

  // `addTaggedSymbolReferences` has already checked that we have RELA
  // relocations, the only other way to get written addends is with
  // --apply-dynamic-relocs.
  if (!taggedSymbolReferenceCount.empty() && ctx.arg.writeAddends)
    ErrAlways(ctx) << "--apply-dynamic-relocs cannot be used with MTE globals";

  // Now, `taggedSymbolReferenceCount` should only contain symbols that are
  // defined as tagged exactly the same amount as it's referenced, meaning all
  // uses are tagged.
  for (auto &[symbol, remainingTaggedRefs] : taggedSymbolReferenceCount) {
    assert(remainingTaggedRefs == 0 &&
            "Symbol is defined as tagged more times than it's used");
    if (isDlsSymbol(*symbol))
      Err(ctx) << "DLS symbol '" << symbol << "' cannot be MTE-tagged";
    else
      symbol->setIsTagged(true);
  }
}

void elf::setAArch64TargetInfo(Ctx &ctx) {
  if ((ctx.arg.andFeatures & GNU_PROPERTY_AARCH64_FEATURE_1_BTI) ||
      ctx.arg.zPacPlt)
    ctx.target.reset(new AArch64BtiPac(ctx));
  else
    ctx.target.reset(new AArch64(ctx));
}
