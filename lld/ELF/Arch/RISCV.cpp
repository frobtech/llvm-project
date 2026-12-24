//===- RISCV.cpp ----------------------------------------------------------===//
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
#include "llvm/Support/CheckedArithmetic.h"
#include "llvm/Support/ELFAttributes.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/RISCVAttributeParser.h"
#include "llvm/Support/RISCVAttributes.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/TargetParser/RISCVISAInfo.h"

using namespace llvm;
using namespace llvm::object;
using namespace llvm::support::endian;
using namespace llvm::ELF;
using namespace lld;
using namespace lld::elf;

namespace {

class RISCV final : public TargetInfo {
public:
  RISCV(Ctx &);
  uint32_t calcEFlags() const override;
  int64_t getImplicitAddend(const uint8_t *buf, RelType type) const override;
  void writeGotHeader(uint8_t *buf) const override;
  void writeGotPlt(uint8_t *buf, const Symbol &s) const override;
  void writeIgotPlt(uint8_t *buf, const Symbol &s) const override;
  void writePltHeader(uint8_t *buf) const override;
  void writePlt(uint8_t *buf, const Symbol &sym,
                uint64_t pltEntryAddr) const override;
  void scanSectionImpl(InputSection &, ArrayRef<Elf_Rela>,
                       unsigned shard) override;
  RelType getDynRel(RelType type) const override;
  RelExpr getRelExpr(RelType type, const Symbol &s,
                     const uint8_t *loc) const override;
  void relocate(uint8_t *loc, const Relocation &rel,
                uint64_t val) const override;
  void relocateAlloc(InputSection &sec, uint8_t *buf) const override;
  const DlsRelaxHooks *getDlsRelaxHooks() const override;
  bool relaxOnce(int pass) const override;
  bool synthesizeAlignForInput(uint64_t &dot, InputSection *sec);
  template <class ELFT> void finalizeSynthesizeAligns();
  bool synthesizeAlign(uint64_t &dot, InputSection *sec) override;
  void finalizeRelax(int passes) const override;

  // The following two variables are used by synthesized ALIGN relocations.
  InputSection *baseSec = nullptr;
  // r_offset and r_addend pairs.
  SmallVector<std::pair<uint64_t, uint64_t>, 0> synthesizedAligns;
};
} // end anonymous namespace

// These are internal relocation numbers for GP/X0 relaxation. They aren't part
// of the psABI spec.
#define INTERNAL_R_RISCV_GPREL_I 256
#define INTERNAL_R_RISCV_GPREL_S 257
#define INTERNAL_R_RISCV_X0REL_I 258
#define INTERNAL_R_RISCV_X0REL_S 259

const uint64_t dtpOffset = 0x800;

namespace {
enum Op {
  ADDI = 0x13,
  AUIPC = 0x17,
  JALR = 0x67,
  LD = 0x3003,
  LUI = 0x37,
  LW = 0x2003,
  SRLI = 0x5013,
  SUB = 0x40000033,
};

enum Reg {
  X_X0 = 0,
  X_RA = 1,
  X_GP = 3,
  X_TP = 4,
  X_T0 = 5,
  X_T1 = 6,
  X_T2 = 7,
  X_A0 = 10,
  X_T3 = 28,
};
} // namespace

static uint32_t hi20(uint32_t val) { return (val + 0x800) >> 12; }
static uint32_t lo12(uint32_t val) { return val & 4095; }

static uint32_t itype(uint32_t op, uint32_t rd, uint32_t rs1, uint32_t imm) {
  return op | (rd << 7) | (rs1 << 15) | (imm << 20);
}
static uint32_t rtype(uint32_t op, uint32_t rd, uint32_t rs1, uint32_t rs2) {
  return op | (rd << 7) | (rs1 << 15) | (rs2 << 20);
}
static uint32_t utype(uint32_t op, uint32_t rd, uint32_t imm) {
  return op | (rd << 7) | (imm << 12);
}

// Extract bits v[begin:end], where range is inclusive, and begin must be < 63.
static uint32_t extractBits(uint64_t v, uint32_t begin, uint32_t end) {
  return (v & ((1ULL << (begin + 1)) - 1)) >> end;
}

static uint32_t setLO12_I(uint32_t insn, uint32_t imm) {
  return (insn & 0xfffff) | (imm << 20);
}
static uint32_t setLO12_S(uint32_t insn, uint32_t imm) {
  return (insn & 0x1fff07f) | (extractBits(imm, 11, 5) << 25) |
         (extractBits(imm, 4, 0) << 7);
}

RISCV::RISCV(Ctx &ctx) : TargetInfo(ctx) {
  copyRel = R_RISCV_COPY;
  pltRel = R_RISCV_JUMP_SLOT;
  relativeRel = R_RISCV_RELATIVE;
  dlsRelativeRel = R_RISCV_DLS_RELATIVE;
  iRelativeRel = R_RISCV_IRELATIVE;
  if (ctx.arg.is64) {
    symbolicRel = R_RISCV_64;
    tlsModuleIndexRel = R_RISCV_TLS_DTPMOD64;
    tlsOffsetRel = R_RISCV_TLS_DTPREL64;
    tlsGotRel = R_RISCV_TLS_TPREL64;
  } else {
    symbolicRel = R_RISCV_32;
    tlsModuleIndexRel = R_RISCV_TLS_DTPMOD32;
    tlsOffsetRel = R_RISCV_TLS_DTPREL32;
    tlsGotRel = R_RISCV_TLS_TPREL32;
  }
  gotRel = symbolicRel;
  tlsDescRel = R_RISCV_TLSDESC;

  // .got[0] = _DYNAMIC
  gotHeaderEntriesNum = 1;

  // .got.plt[0] = _dl_runtime_resolve, .got.plt[1] = link_map
  gotPltHeaderEntriesNum = 2;

  pltHeaderSize = 32;
  pltEntrySize = 16;
  ipltEntrySize = 16;
}

uint32_t RISCV::calcEFlags() const {
  // If there are only binary input files (from -b binary), use a
  // value of 0 for the ELF header flags.
  if (ctx.objectFiles.empty())
    return 0;

  uint32_t target = ctx.objectFiles.front()->eflags;
  for (InputFile *f : ctx.objectFiles) {
    uint32_t eflags = f->eflags;
    if (eflags & EF_RISCV_RVC)
      target |= EF_RISCV_RVC;

    if ((eflags & EF_RISCV_FLOAT_ABI) != (target & EF_RISCV_FLOAT_ABI))
      Err(ctx) << f
               << ": cannot link object files with different "
                  "floating-point ABI from "
               << ctx.objectFiles[0];

    if ((eflags & EF_RISCV_RVE) != (target & EF_RISCV_RVE))
      Err(ctx) << f << ": cannot link object files with different EF_RISCV_RVE";
  }

  return target;
}

int64_t RISCV::getImplicitAddend(const uint8_t *buf, RelType type) const {
  switch (type) {
  default:
    InternalErr(ctx, buf) << "cannot read addend for relocation " << type;
    return 0;
  case R_RISCV_32:
  case R_RISCV_TLS_DTPMOD32:
  case R_RISCV_TLS_DTPREL32:
  case R_RISCV_TLS_TPREL32:
    return SignExtend64<32>(read32le(buf));
  case R_RISCV_64:
  case R_RISCV_TLS_DTPMOD64:
  case R_RISCV_TLS_DTPREL64:
  case R_RISCV_TLS_TPREL64:
    return read64le(buf);
  case R_RISCV_RELATIVE:
  case R_RISCV_DLS_RELATIVE:
  case R_RISCV_IRELATIVE:
    return ctx.arg.is64 ? read64le(buf) : read32le(buf);
  case R_RISCV_NONE:
  case R_RISCV_JUMP_SLOT:
    // These relocations are defined as not having an implicit addend.
    return 0;
  case R_RISCV_TLSDESC:
    return ctx.arg.is64 ? read64le(buf + 8) : read32le(buf + 4);
  }
}

void RISCV::writeGotHeader(uint8_t *buf) const {
  if (ctx.arg.is64)
    write64le(buf, ctx.in.dynamic->getVA());
  else
    write32le(buf, ctx.in.dynamic->getVA());
}

void RISCV::writeGotPlt(uint8_t *buf, const Symbol &s) const {
  if (ctx.arg.is64)
    write64le(buf, ctx.in.plt->getVA());
  else
    write32le(buf, ctx.in.plt->getVA());
}

void RISCV::writeIgotPlt(uint8_t *buf, const Symbol &s) const {
  if (ctx.arg.writeAddends) {
    if (ctx.arg.is64)
      write64le(buf, s.getVA(ctx));
    else
      write32le(buf, s.getVA(ctx));
  }
}

void RISCV::writePltHeader(uint8_t *buf) const {
  // If using lpad (CFI):
  //
  // 1:  auipc  t3, %pcrel_hi(.got.plt)
  //     sub    t1, t1, t2
  //     l[w|d] t2, %pcrel_lo(1b)(t3)
  //     addi   t1, t1, -(hdr size + 16)
  //     addi   t0, t3, %pcrel_lo(1b)
  //     srli   t1, t1, log2(16/PTRSIZE)
  //     l[w|d] t0, PTRSIZE(t0)
  //     jr     t2
  //
  // If not using lpad:
  //
  // 1:  auipc  t2, %pcrel_hi(.got.plt)
  //     sub    t1, t1, t3
  //     l[w|d] t3, %pcrel_lo(1b)(t2)     ; t3 = _dl_runtime_resolve
  //     addi   t1, t1, -pltHeaderSize-12 ; t1 = &.plt[i] - &.plt[0]
  //     addi   t0, t2, %pcrel_lo(1b)
  //     srli   t1, t1, (rv64?1:2)        ; t1 = &.got.plt[i] - &.got.plt[0]
  //     l[w|d] t0, Wordsize(t0)          ; t0 = link_map
  //     jr     t3
  bool lpad =
      ctx.arg.andFeatures & GNU_PROPERTY_RISCV_FEATURE_1_CFI_LP_UNLABELED;
  uint32_t offset = ctx.in.gotPlt->getVA() - ctx.in.plt->getVA();
  uint32_t load = ctx.arg.is64 ? LD : LW;
  uint32_t auipcReg = lpad ? X_T3 : X_T2;
  uint32_t workReg = lpad ? X_T2 : X_T3;

  write32le(buf + 0, utype(AUIPC, auipcReg, hi20(offset)));
  write32le(buf + 4, rtype(SUB, X_T1, X_T1, workReg));
  write32le(buf + 8, itype(load, workReg, auipcReg, lo12(offset)));
  write32le(buf + 12, itype(ADDI, X_T1, X_T1,
                            -ctx.target->pltHeaderSize - (lpad ? 16 : 12)));
  write32le(buf + 16, itype(ADDI, X_T0, auipcReg, lo12(offset)));
  write32le(buf + 20, itype(SRLI, X_T1, X_T1, ctx.arg.is64 ? 1 : 2));
  write32le(buf + 24, itype(load, X_T0, X_T0, ctx.arg.wordsize));
  write32le(buf + 28, itype(JALR, X_X0, workReg, 0));
}

void RISCV::writePlt(uint8_t *buf, const Symbol &sym,
                     uint64_t pltEntryAddr) const {
  // If using lpad:
  //
  //     lpad 0
  // 1:  auipc   t2, %pcrel_hi(function@.got.plt)
  //     l[w|d]  t2, %pcrel_lo(1b)(t2)
  //     jalr    t1, t2
  //
  // If not using lpad:
  //
  // 1:  auipc   t3, %pcrel_hi(f@.got.plt)
  //     l[w|d]  t3, %pcrel_lo(1b)(t3)
  //     jalr    t1, t3
  //     nop
  bool lpad =
      ctx.arg.andFeatures & GNU_PROPERTY_RISCV_FEATURE_1_CFI_LP_UNLABELED;
  uint32_t auipcOffset = lpad * 4;
  uint32_t offset = sym.getGotPltVA(ctx) - pltEntryAddr - auipcOffset;
  uint32_t rd = lpad ? X_T2 : X_T3;
  if (lpad)
    write32le(buf + 0, utype(AUIPC, X_X0, 0)); // lpad 0
  write32le(buf + 0 + auipcOffset, utype(AUIPC, rd, hi20(offset)));
  write32le(buf + 4 + auipcOffset,
            itype(ctx.arg.is64 ? LD : LW, rd, rd, lo12(offset)));
  write32le(buf + 8 + auipcOffset, itype(JALR, X_T1, rd, 0));
  if (!lpad)
    write32le(buf + 12, itype(ADDI, X_X0, X_X0, 0));
}

RelType RISCV::getDynRel(RelType type) const {
  return type == ctx.target->symbolicRel ? type
                                         : static_cast<RelType>(R_RISCV_NONE);
}

// Only needed to support relocations used by relocateNonAlloc and
// preprocessRelocs.
RelExpr RISCV::getRelExpr(const RelType type, const Symbol &s,
                          const uint8_t *loc) const {
  switch (type) {
  case R_RISCV_NONE:
    return R_NONE;
  case R_RISCV_32:
  case R_RISCV_64:
    return R_ABS;
  case R_RISCV_ADD8:
  case R_RISCV_ADD16:
  case R_RISCV_ADD32:
  case R_RISCV_ADD64:
  case R_RISCV_SET6:
  case R_RISCV_SET8:
  case R_RISCV_SET16:
  case R_RISCV_SET32:
  case R_RISCV_SUB6:
  case R_RISCV_SUB8:
  case R_RISCV_SUB16:
  case R_RISCV_SUB32:
  case R_RISCV_SUB64:
    return RE_RISCV_ADD;
  case R_RISCV_32_PCREL:
    return R_PC;
  case R_RISCV_SET_ULEB128:
  case R_RISCV_SUB_ULEB128:
    return RE_RISCV_LEB128;
  default:
    Err(ctx) << getErrorLoc(ctx, loc) << "unknown relocation (" << type.v
             << ") against symbol " << &s;
    return R_NONE;
  }
}

void RISCV::scanSectionImpl(InputSection &sec, ArrayRef<Elf_Rela> rels,
                            unsigned shard) {
  RelocScan rs(ctx, &sec, shard);
  // Many relocations end up in sec.relocations.
  sec.relocations.reserve(rels.size());

  StringRef vendor;
  for (auto it = rels.begin(); it != rels.end(); ++it) {
    RelType type = it->getType(false);
    uint32_t symIndex = it->getSymbol(false);
    Symbol &sym = sec.file->getSymbol(symIndex);
    uint64_t offset = it->r_offset;
    if (sym.isUndefined() && symIndex != 0 &&
        rs.maybeReportUndefined(cast<Undefined>(sym), offset))
      continue;
    int64_t addend = it->r_addend;
    RelExpr expr;
    // Relocation types that only need a RelExpr set `expr` and break out of
    // the switch to reach rs.process(). Types that need special handling
    // (fast-path helpers, TLS) call a handler and use `continue`.
    switch (type) {
    case R_RISCV_NONE:
      continue;

    // Absolute relocations:
    case R_RISCV_32:
    case R_RISCV_64:
    case R_RISCV_HI20:
    case R_RISCV_LO12_I:
    case R_RISCV_LO12_S:
      expr = R_ABS;
      break;

    // PC-relative relocations:
    case R_RISCV_JAL:
    case R_RISCV_BRANCH:
    case R_RISCV_PCREL_HI20:
    case R_RISCV_RVC_BRANCH:
    case R_RISCV_RVC_JUMP:
    case R_RISCV_32_PCREL:
      rs.processR_PC(type, offset, addend, sym);
      continue;
    case R_RISCV_PCREL_LO12_I:
    case R_RISCV_PCREL_LO12_S:
      expr = RE_RISCV_PC_INDIRECT;
      break;

    // DLS relaxation relocations: these reference a local `.L` marker label
    // rather than the target global directly. Record them as R_DLS_RELAX and
    // skip normal GOT/PLT scanning; prepareDlsGotRelaxation validates their
    // linkage and applyDlsRelaxations patches the encodings.
    case R_RISCV_DLS_LO12_I:
    case R_RISCV_DLS_LO12_S:
      sec.addReloc({R_DLS_RELAX, type, offset, addend, &sym});
      continue;

    // PLT-generating relocations:
    case R_RISCV_CALL:
    case R_RISCV_CALL_PLT:
    case R_RISCV_PLT32:
      rs.processR_PLT_PC(type, offset, addend, sym);
      continue;

    // GOT-generating relocations:
    case R_RISCV_GOT_HI20:
    case R_RISCV_GOT32_PCREL:
      expr = R_GOT_PC;
      break;

    // TLS relocations:
    case R_RISCV_TPREL_HI20:
    case R_RISCV_TPREL_LO12_I:
    case R_RISCV_TPREL_LO12_S:
      if (rs.checkTlsLe(offset, sym, type))
        continue;
      expr = R_TPREL;
      break;
    case R_RISCV_TLS_GOT_HI20:
      // There is no IE to LE optimization.
      rs.handleTlsIe<false>(R_GOT_PC, type, offset, addend, sym);
      continue;
    case R_RISCV_TLS_GD_HI20:
      // There is no GD to IE/LE optimization.
      rs.handleTlsGd(R_TLSGD_PC, R_NONE, R_NONE, type, offset, addend, sym);
      continue;

    // TLSDESC relocations:
    case R_RISCV_TLSDESC_HI20:
      rs.handleTlsDesc(R_TLSDESC_PC, R_GOT_PC, type, offset, addend, sym);
      continue;
    case R_RISCV_TLSDESC_LOAD_LO12:
    case R_RISCV_TLSDESC_ADD_LO12:
      // R_RISCV_TLSDESC_{LOAD_LO12,ADD_LO12,CALL} reference a label, not the
      // TLS symbol, so we cannot use handleTlsDesc (which sets NEEDS_TLSDESC).
      // For TLSDESC->IE, use R_TPREL as well, but relocateAlloc uses isToLe
      // (from HI20) to select the correct transform.
      sec.addReloc({ctx.arg.shared ? R_TLSDESC_PC : R_TPREL, type, offset,
                    addend, &sym});
      continue;
    case R_RISCV_TLSDESC_CALL:
      if (!ctx.arg.shared)
        sec.addReloc({R_TPREL, type, offset, addend, &sym});
      continue;

    // Relaxation hints:
    case R_RISCV_ALIGN:
      sec.addReloc({R_RELAX_HINT, type, offset, addend, &sym});
      continue;
    case R_RISCV_TPREL_ADD:
    case R_RISCV_RELAX:
      if (ctx.arg.relax)
        sec.addReloc({R_RELAX_HINT, type, offset, addend, &sym});
      continue;

    // Misc relocations:
    case R_RISCV_ADD8:
    case R_RISCV_ADD16:
    case R_RISCV_ADD32:
    case R_RISCV_ADD64:
    case R_RISCV_SET6:
    case R_RISCV_SET8:
    case R_RISCV_SET16:
    case R_RISCV_SET32:
    case R_RISCV_SUB6:
    case R_RISCV_SUB8:
    case R_RISCV_SUB16:
    case R_RISCV_SUB32:
    case R_RISCV_SUB64:
      expr = RE_RISCV_ADD;
      break;
    case R_RISCV_SET_ULEB128:
    case R_RISCV_SUB_ULEB128:
      expr = RE_RISCV_LEB128;
      break;

    case R_RISCV_VENDOR: {
      auto it1 = it;
      ++it1;
      if (it1 == rels.end() || it1->getType(false) - 192u > 63u) {
        Err(ctx) << getErrorLoc(ctx, sec.content().data() + offset)
                 << "R_RISCV_VENDOR is not followed by a relocation of code "
                    "192 to 255";
        continue;
      }
      vendor = sym.getName();
    }
      continue;
    default:
      auto diag = Err(ctx);
      diag << getErrorLoc(ctx, sec.content().data() + offset);
      if (!vendor.empty()) {
        diag << "unknown vendor-specific relocation (" << type.v
             << ") in namespace '" << vendor << "' against symbol '" << &sym
             << "'";
        vendor = "";
      } else {
        diag << "unknown relocation (" << type.v << ") against symbol " << &sym;
      }
      continue;
    }
    rs.process(expr, type, offset, sym, addend);
  }

  // Sort relocations by offset for more efficient searching for
  // R_RISCV_PCREL_HI20.
  llvm::stable_sort(sec.relocs(),
                    [](const Relocation &lhs, const Relocation &rhs) {
                      return lhs.offset < rhs.offset;
                    });
}

void RISCV::relocate(uint8_t *loc, const Relocation &rel, uint64_t val) const {
  const unsigned bits = ctx.arg.wordsize * 8;

  switch (rel.type) {
  case R_RISCV_32:
    write32le(loc, val);
    return;
  case R_RISCV_64:
    write64le(loc, val);
    return;

  case R_RISCV_RVC_BRANCH: {
    checkInt(ctx, loc, val, 9, rel);
    checkAlignment(ctx, loc, val, 2, rel);
    uint16_t insn = read16le(loc) & 0xE383;
    uint16_t imm8 = extractBits(val, 8, 8) << 12;
    uint16_t imm4_3 = extractBits(val, 4, 3) << 10;
    uint16_t imm7_6 = extractBits(val, 7, 6) << 5;
    uint16_t imm2_1 = extractBits(val, 2, 1) << 3;
    uint16_t imm5 = extractBits(val, 5, 5) << 2;
    insn |= imm8 | imm4_3 | imm7_6 | imm2_1 | imm5;

    write16le(loc, insn);
    return;
  }

  case R_RISCV_RVC_JUMP: {
    checkInt(ctx, loc, val, 12, rel);
    checkAlignment(ctx, loc, val, 2, rel);
    uint16_t insn = read16le(loc) & 0xE003;
    uint16_t imm11 = extractBits(val, 11, 11) << 12;
    uint16_t imm4 = extractBits(val, 4, 4) << 11;
    uint16_t imm9_8 = extractBits(val, 9, 8) << 9;
    uint16_t imm10 = extractBits(val, 10, 10) << 8;
    uint16_t imm6 = extractBits(val, 6, 6) << 7;
    uint16_t imm7 = extractBits(val, 7, 7) << 6;
    uint16_t imm3_1 = extractBits(val, 3, 1) << 3;
    uint16_t imm5 = extractBits(val, 5, 5) << 2;
    insn |= imm11 | imm4 | imm9_8 | imm10 | imm6 | imm7 | imm3_1 | imm5;

    write16le(loc, insn);
    return;
  }

  case R_RISCV_JAL: {
    checkInt(ctx, loc, val, 21, rel);
    checkAlignment(ctx, loc, val, 2, rel);

    uint32_t insn = read32le(loc) & 0xFFF;
    uint32_t imm20 = extractBits(val, 20, 20) << 31;
    uint32_t imm10_1 = extractBits(val, 10, 1) << 21;
    uint32_t imm11 = extractBits(val, 11, 11) << 20;
    uint32_t imm19_12 = extractBits(val, 19, 12) << 12;
    insn |= imm20 | imm10_1 | imm11 | imm19_12;

    write32le(loc, insn);
    return;
  }

  case R_RISCV_BRANCH: {
    checkInt(ctx, loc, val, 13, rel);
    checkAlignment(ctx, loc, val, 2, rel);

    uint32_t insn = read32le(loc) & 0x1FFF07F;
    uint32_t imm12 = extractBits(val, 12, 12) << 31;
    uint32_t imm10_5 = extractBits(val, 10, 5) << 25;
    uint32_t imm4_1 = extractBits(val, 4, 1) << 8;
    uint32_t imm11 = extractBits(val, 11, 11) << 7;
    insn |= imm12 | imm10_5 | imm4_1 | imm11;

    write32le(loc, insn);
    return;
  }

  // auipc + jalr pair
  case R_RISCV_CALL:
  case R_RISCV_CALL_PLT: {
    int64_t hi = SignExtend64(val + 0x800, bits) >> 12;
    checkInt(ctx, loc, hi, 20, rel);
    if (isInt<20>(hi)) {
      relocateNoSym(loc, R_RISCV_PCREL_HI20, val);
      relocateNoSym(loc + 4, R_RISCV_PCREL_LO12_I, val);
    }
    return;
  }

  case R_RISCV_GOT_HI20:
  case R_RISCV_PCREL_HI20:
  case R_RISCV_TLSDESC_HI20:
  case R_RISCV_TLS_GD_HI20:
  case R_RISCV_TLS_GOT_HI20:
  case R_RISCV_TPREL_HI20:
  case R_RISCV_HI20: {
    uint64_t hi = val + 0x800;
    checkInt(ctx, loc, SignExtend64(hi, bits) >> 12, 20, rel);
    write32le(loc, (read32le(loc) & 0xFFF) | (hi & 0xFFFFF000));
    return;
  }

  case R_RISCV_PCREL_LO12_I:
  case R_RISCV_TLSDESC_LOAD_LO12:
  case R_RISCV_TLSDESC_ADD_LO12:
  case R_RISCV_TPREL_LO12_I:
  case R_RISCV_LO12_I: {
    uint64_t hi = (val + 0x800) >> 12;
    uint64_t lo = val - (hi << 12);
    write32le(loc, setLO12_I(read32le(loc), lo & 0xfff));
    return;
  }

  case R_RISCV_PCREL_LO12_S:
  case R_RISCV_TPREL_LO12_S:
  case R_RISCV_LO12_S: {
    uint64_t hi = (val + 0x800) >> 12;
    uint64_t lo = val - (hi << 12);
    write32le(loc, setLO12_S(read32le(loc), lo));
    return;
  }

  case INTERNAL_R_RISCV_X0REL_I:
  case INTERNAL_R_RISCV_X0REL_S: {
    checkInt(ctx, loc, val, 12, rel);
    uint32_t insn = (read32le(loc) & ~(31 << 15)) | (X_X0 << 15);
    if (rel.type == INTERNAL_R_RISCV_X0REL_I)
      insn = setLO12_I(insn, val);
    else
      insn = setLO12_S(insn, val);
    write32le(loc, insn);
    return;
  }

  case INTERNAL_R_RISCV_GPREL_I:
  case INTERNAL_R_RISCV_GPREL_S: {
    Defined *gp = ctx.sym.riscvGlobalPointer;
    int64_t displace = SignExtend64(val - gp->getVA(ctx), bits);
    checkInt(ctx, loc, displace, 12, rel);
    uint32_t insn = (read32le(loc) & ~(31 << 15)) | (X_GP << 15);
    if (rel.type == INTERNAL_R_RISCV_GPREL_I)
      insn = setLO12_I(insn, displace);
    else
      insn = setLO12_S(insn, displace);
    write32le(loc, insn);
    return;
  }

  case R_RISCV_ADD8:
    *loc += val;
    return;
  case R_RISCV_ADD16:
    write16le(loc, read16le(loc) + val);
    return;
  case R_RISCV_ADD32:
    write32le(loc, read32le(loc) + val);
    return;
  case R_RISCV_ADD64:
    write64le(loc, read64le(loc) + val);
    return;
  case R_RISCV_SUB6:
    *loc = (*loc & 0xc0) | (((*loc & 0x3f) - val) & 0x3f);
    return;
  case R_RISCV_SUB8:
    *loc -= val;
    return;
  case R_RISCV_SUB16:
    write16le(loc, read16le(loc) - val);
    return;
  case R_RISCV_SUB32:
    write32le(loc, read32le(loc) - val);
    return;
  case R_RISCV_SUB64:
    write64le(loc, read64le(loc) - val);
    return;
  case R_RISCV_SET6:
    *loc = (*loc & 0xc0) | (val & 0x3f);
    return;
  case R_RISCV_SET8:
    *loc = val;
    return;
  case R_RISCV_SET16:
    write16le(loc, val);
    return;
  case R_RISCV_SET32:
    write32le(loc, val);
    return;
  case R_RISCV_32_PCREL:
  case R_RISCV_PLT32:
  case R_RISCV_GOT32_PCREL:
    checkInt(ctx, loc, val, 32, rel);
    write32le(loc, val);
    return;

  case R_RISCV_TLS_DTPREL32:
    write32le(loc, val - dtpOffset);
    break;
  case R_RISCV_TLS_DTPREL64:
    write64le(loc, val - dtpOffset);
    break;

  case R_RISCV_RELAX:
    return;
  case R_RISCV_TLSDESC:
    // The addend is stored in the second word.
    if (ctx.arg.is64)
      write64le(loc + 8, val);
    else
      write32le(loc + 4, val);
    break;
  default:
    llvm_unreachable("unknown relocation");
  }
}

static bool relaxable(ArrayRef<Relocation> relocs, size_t i) {
  return i + 1 != relocs.size() && relocs[i + 1].type == R_RISCV_RELAX;
}

static void tlsdescToIe(Ctx &ctx, uint8_t *loc, const Relocation &rel,
                        uint64_t val) {
  switch (rel.type) {
  case R_RISCV_TLSDESC_HI20:
  case R_RISCV_TLSDESC_LOAD_LO12:
    write32le(loc, 0x00000013); // nop
    break;
  case R_RISCV_TLSDESC_ADD_LO12:
    write32le(loc, utype(AUIPC, X_A0, hi20(val))); // auipc a0,<hi20>
    break;
  case R_RISCV_TLSDESC_CALL:
    if (ctx.arg.is64)
      write32le(loc, itype(LD, X_A0, X_A0, lo12(val))); // ld a0,<lo12>(a0)
    else
      write32le(loc, itype(LW, X_A0, X_A0, lo12(val))); // lw a0,<lo12>(a0)
    break;
  default:
    llvm_unreachable("unsupported relocation for TLSDESC to IE");
  }
}

static void tlsdescToLe(uint8_t *loc, const Relocation &rel, uint64_t val) {
  switch (rel.type) {
  case R_RISCV_TLSDESC_HI20:
  case R_RISCV_TLSDESC_LOAD_LO12:
    write32le(loc, 0x00000013); // nop
    return;
  case R_RISCV_TLSDESC_ADD_LO12:
    if (isInt<12>(val))
      write32le(loc, 0x00000013); // nop
    else
      write32le(loc, utype(LUI, X_A0, hi20(val))); // lui a0,<hi20>
    return;
  case R_RISCV_TLSDESC_CALL:
    if (isInt<12>(val))
      write32le(loc, itype(ADDI, X_A0, 0, val)); // addi a0,zero,<lo12>
    else
      write32le(loc, itype(ADDI, X_A0, X_A0, lo12(val))); // addi a0,a0,<lo12>
    return;
  default:
    llvm_unreachable("unsupported relocation for TLSDESC to LE");
  }
}

static bool isRiscvDiffReloc(RelType type) {
  switch (type) {
  case R_RISCV_ADD8:
  case R_RISCV_ADD16:
  case R_RISCV_ADD32:
  case R_RISCV_ADD64:
  case R_RISCV_SET6:
  case R_RISCV_SET8:
  case R_RISCV_SET16:
  case R_RISCV_SET32:
  case R_RISCV_SET_ULEB128:
  case R_RISCV_SUB6:
  case R_RISCV_SUB8:
  case R_RISCV_SUB16:
  case R_RISCV_SUB32:
  case R_RISCV_SUB64:
  case R_RISCV_SUB_ULEB128:
    return true;
  default:
    return false;
  }
}

void RISCV::relocateAlloc(InputSection &sec, uint8_t *buf) const {
  uint64_t secAddr = sec.getOutputSection()->addr + sec.outSecOff;
  uint64_t tlsdescVal = 0;
  bool tlsdescRelax = false, isToLe = false;
  const ArrayRef<Relocation> relocs = sec.relocs();
  if (!ctx.arg.relocatable) {
    for (size_t i = 0, size = relocs.size(); i < size;) {
      if (!isRiscvDiffReloc(relocs[i].type)) {
        ++i;
        continue;
      }
      size_t j = i + 1;
      while (j < size && relocs[j].offset == relocs[i].offset &&
             isRiscvDiffReloc(relocs[j].type))
        ++j;
      int dlsWeight = 0;
      const Relocation *dlsRel = nullptr;
      for (size_t k = i; k != j; ++k) {
        const Relocation &r = relocs[k];
        const bool isDls = r.sym && isDlsSymbol(*r.sym);
        if (isDls && !dlsRel)
          dlsRel = &r;
        switch (r.type) {
        case R_RISCV_SET6:
        case R_RISCV_SET8:
        case R_RISCV_SET16:
        case R_RISCV_SET32:
        case R_RISCV_SET_ULEB128:
          dlsWeight = isDls ? 1 : 0;
          break;
        case R_RISCV_ADD8:
        case R_RISCV_ADD16:
        case R_RISCV_ADD32:
        case R_RISCV_ADD64:
          if (isDls)
            ++dlsWeight;
          break;
        case R_RISCV_SUB6:
        case R_RISCV_SUB8:
        case R_RISCV_SUB16:
        case R_RISCV_SUB32:
        case R_RISCV_SUB64:
        case R_RISCV_SUB_ULEB128:
          if (isDls)
            --dlsWeight;
          break;
        default:
          break;
        }
      }
      if (dlsWeight != 0 && dlsRel)
        Err(ctx) << sec.getLocation(dlsRel->offset) << ": relocation "
                 << dlsRel->type
                 << " cannot refer to DLS symbol: " << dlsRel->sym;
      i = j;
    }
  }
  for (size_t i = 0, size = relocs.size(); i != size; ++i) {
    const Relocation &rel = relocs[i];
    if (rel.expr == R_NONE) // See TargetInfo::relocateAlloc.
      continue;
    uint8_t *loc = buf + rel.offset;
    uint64_t val = sec.getRelocTargetVA(ctx, rel, secAddr + rel.offset);

    switch (rel.type) {
    case R_RISCV_ALIGN:
    case R_RISCV_RELAX:
    case R_RISCV_TPREL_ADD:
      continue;
    case R_RISCV_TLSDESC_HI20:
      if (rel.expr == R_TLSDESC_PC) {
        // Shared object: store &got(sym)-PC for the following L[DW]/ADDI.
        tlsdescVal = val;
        break;
      }
      // Executable: TLSDESC->LE (R_TPREL) or TLSDESC->IE (R_GOT_PC).
      isToLe = rel.expr == R_TPREL;
      if (isToLe) {
        tlsdescVal = val;
      } else {
        // tlsdescVal will be finalized after we see R_RISCV_TLSDESC_ADD_LO12.
        // The net effect is that tlsdescVal will be smaller than `val` to
        // take into account of NOP instructions (in the absence of
        // R_RISCV_RELAX) before AUIPC.
        tlsdescVal = val + rel.offset;
      }
      tlsdescRelax = relaxable(relocs, i);
      if (!tlsdescRelax) {
        if (isToLe)
          tlsdescToLe(loc, rel, val);
        else
          tlsdescToIe(ctx, loc, rel, val);
      }
      continue;
    case R_RISCV_TLSDESC_LOAD_LO12:
    case R_RISCV_TLSDESC_ADD_LO12:
    case R_RISCV_TLSDESC_CALL:
      if (rel.expr == R_TLSDESC_PC) {
        // Shared object: propagate the stored GOT value.
        val = tlsdescVal;
        break;
      }
      // Executable: IE or LE instruction rewrite.
      if (!isToLe && rel.type == R_RISCV_TLSDESC_ADD_LO12)
        tlsdescVal -= rel.offset;
      val = tlsdescVal;
      // When NOP conversion is eligible and relaxation applies, don't write a
      // NOP in case an unrelated instruction follows the current instruction.
      if (tlsdescRelax &&
          (rel.type == R_RISCV_TLSDESC_LOAD_LO12 ||
           (rel.type == R_RISCV_TLSDESC_ADD_LO12 && isToLe && !hi20(val))))
        continue;
      if (isToLe)
        tlsdescToLe(loc, rel, val);
      else
        tlsdescToIe(ctx, loc, rel, val);
      continue;
    case R_RISCV_SET_ULEB128:
      if (i + 1 < size) {
        const Relocation &rel1 = relocs[i + 1];
        if (rel1.type == R_RISCV_SUB_ULEB128 && rel.offset == rel1.offset) {
          auto val = rel.sym->getVA(ctx, rel.addend) -
                     rel1.sym->getVA(ctx, rel1.addend);
          if (overwriteULEB128(loc, val) >= 0x80)
            Err(ctx) << sec.getLocation(rel.offset) << ": ULEB128 value " << val
                     << " exceeds available space; references '" << rel.sym
                     << "'";
          ++i;
          continue;
        }
      }
      Err(ctx) << sec.getLocation(rel.offset)
               << ": R_RISCV_SET_ULEB128 not paired with R_RISCV_SUB_ULEB128";
      return;
    default:
      break;
    }
    relocate(loc, rel, val);
  }
  // Patch DLS relaxation groups after standard relocations so dependent
  // R_RISCV_DLS_LO12_{I,S} instructions and suppressed non-DLS GOT sequences
  // are finalized on top of the relocated section contents.
  if (ctx.dlsRelax)
    applyDlsRelaxations(ctx, sec, buf);
}

void elf::initSymbolAnchors(Ctx &ctx) {
  SmallVector<InputSection *, 0> storage;
  for (OutputSection *osec : ctx.outputSections) {
    if (!(osec->flags & SHF_EXECINSTR))
      continue;
    for (InputSection *sec : getInputSections(*osec, storage)) {
      if (!sec->shndx)
        continue;
      auto *aux = make<RelaxAux>();
      aux->origSize = sec->size;
      sec->setRelaxAux(aux);
      if (sec->relocs().size()) {
        aux->relocDeltas = std::make_unique<uint32_t[]>(sec->relocs().size());
        aux->relocTypes = std::make_unique<RelType[]>(sec->relocs().size());
      }
    }
  }
  // Store symbol anchors for adjusting st_value/st_size during relaxation.
  // We include symbols where d->file == file for the prevailing copies.
  //
  // For a defined symbol foo, we may have `d->file != file` with --wrap=foo.
  // We should process foo, as the defining object file's symbol table may not
  // contain foo after redirectSymbols changed the foo entry to __wrap_foo. Use
  // `d->scriptDefined` to include such symbols.
  //
  // `relaxAux->anchors` may contain duplicate symbols, but that is fine.
  auto addAnchor = [](Defined *d) {
    if (auto *sec = d->section; sec && sec->isDirectToOS())
      if (RelaxAux *aux = sec->relaxAux(); aux && sec->flags & SHF_EXECINSTR) {
        // If sec is discarded, relaxAux will be nullptr.
        aux->anchors.push_back({d->value, d, false});
        aux->anchors.push_back({d->value + d->size, d, true});
      }
  };
  for (InputFile *file : ctx.objectFiles)
    for (Symbol *sym : file->getSymbols()) {
      auto *d = dyn_cast<Defined>(sym);
      if (d && (d->file == file || d->scriptDefined))
        addAnchor(d);
    }
  // Add anchors for IRELATIVE symbols (see `handleNonPreemptibleIfunc`).
  // Their values must be adjusted so IRELATIVE addends remain correct.
  for (Defined *d : ctx.irelativeSyms)
    addAnchor(d);
  // Sort anchors by offset so that we can find the closest relocation
  // efficiently. For a zero size symbol, ensure that its start anchor precedes
  // its end anchor. For two symbols with anchors at the same offset, their
  // order does not matter.
  for (OutputSection *osec : ctx.outputSections) {
    if (!(osec->flags & SHF_EXECINSTR))
      continue;
    for (InputSection *sec : getInputSections(*osec, storage)) {
      RelaxAux *aux = sec->relaxAux();
      if (!aux)
        continue;
      llvm::sort(aux->anchors, [](auto &a, auto &b) {
        return std::make_pair(a.offset, a.end) <
               std::make_pair(b.offset, b.end);
      });
    }
  }
}

// Relax R_RISCV_CALL/R_RISCV_CALL_PLT auipc+jalr to c.j, c.jal, or jal.
static void relaxCall(Ctx &ctx, const InputSection &sec, size_t i, uint64_t loc,
                      Relocation &r, uint32_t &remove) {
  RelaxAux &aux = *sec.relaxAux();
  const bool rvc = sec.file->eflags & EF_RISCV_RVC;
  const Symbol &sym = *r.sym;
  const uint64_t insnPair = read64le(sec.content().data() + r.offset);
  const uint32_t rd = extractBits(insnPair, 32 + 11, 32 + 7);
  const uint64_t dest =
      (r.expr == R_PLT_PC ? sym.getPltVA(ctx) : sym.getVA(ctx)) + r.addend;
  const int64_t displace = dest - loc;

  // When the caller specifies the old value of `remove`, disallow its
  // increment.
  if (remove >= 6 && rvc && isInt<12>(displace) && rd == X_X0) {
    aux.relocTypes[i] = R_RISCV_RVC_JUMP;
    aux.writes.push_back(0xa001); // c.j
    remove = 6;
  } else if (remove >= 6 && rvc && isInt<12>(displace) && rd == X_RA &&
             !ctx.arg.is64) { // RV32C only
    aux.relocTypes[i] = R_RISCV_RVC_JUMP;
    aux.writes.push_back(0x2001); // c.jal
    remove = 6;
  } else if (remove >= 4 && isInt<21>(displace)) {
    aux.relocTypes[i] = R_RISCV_JAL;
    aux.writes.push_back(0x6f | rd << 7); // jal
    remove = 4;
  } else {
    remove = 0;
  }
}

// Relax local-exec TLS when hi20 is zero.
static void relaxTlsLe(Ctx &ctx, const InputSection &sec, size_t i,
                       uint64_t loc, Relocation &r, uint32_t &remove) {
  RelaxAux &aux = *sec.relaxAux();
  uint64_t val = r.sym->getVA(ctx, r.addend);
  if (hi20(val) != 0)
    return;
  uint32_t insn = read32le(sec.content().data() + r.offset);
  switch (r.type) {
  case R_RISCV_TPREL_HI20:
  case R_RISCV_TPREL_ADD:
    // Remove lui rd, %tprel_hi(x) and add rd, rd, tp, %tprel_add(x).
    aux.relocTypes[i] = R_RISCV_RELAX;
    remove = 4;
    break;
  case R_RISCV_TPREL_LO12_I:
    // addi rd, rd, %tprel_lo(x) => addi rd, tp, st_value(x)
    aux.relocTypes[i] = R_RISCV_32;
    insn = (insn & ~(31 << 15)) | (X_TP << 15);
    aux.writes.push_back(setLO12_I(insn, val));
    break;
  case R_RISCV_TPREL_LO12_S:
    // sw rs, %tprel_lo(x)(rd) => sw rs, st_value(x)(rd)
    aux.relocTypes[i] = R_RISCV_32;
    insn = (insn & ~(31 << 15)) | (X_TP << 15);
    aux.writes.push_back(setLO12_S(insn, val));
    break;
  }
}

static void relaxHi20Lo12(Ctx &ctx, const InputSection &sec, size_t i,
                          uint64_t loc, Relocation &r, uint32_t &remove) {
  // The value of a DLS symbol is an offset in PT_DLS, not an address.
  if (isDlsSymbol(*r.sym))
    return;

  RelaxAux &aux = *sec.relaxAux();

  // Fold into use of x0+offset
  if (isInt<12>(r.sym->getVA(ctx, r.addend))) {
    switch (r.type) {
    case R_RISCV_HI20:
      // Remove lui rd, %hi20(x).
      aux.relocTypes[i] = R_RISCV_RELAX;
      remove = 4;
      break;
    case R_RISCV_LO12_I:
      aux.relocTypes[i] = INTERNAL_R_RISCV_X0REL_I;
      break;
    case R_RISCV_LO12_S:
      aux.relocTypes[i] = INTERNAL_R_RISCV_X0REL_S;
      break;
    }
    return;
  }

  const Defined *gp = ctx.sym.riscvGlobalPointer;
  if (!gp)
    return;

  if (!isInt<12>(r.sym->getVA(ctx, r.addend) - gp->getVA(ctx)))
    return;

  switch (r.type) {
  case R_RISCV_HI20:
    // Remove lui rd, %hi20(x).
    aux.relocTypes[i] = R_RISCV_RELAX;
    remove = 4;
    break;
  case R_RISCV_LO12_I:
    aux.relocTypes[i] = INTERNAL_R_RISCV_GPREL_I;
    break;
  case R_RISCV_LO12_S:
    aux.relocTypes[i] = INTERNAL_R_RISCV_GPREL_S;
    break;
  }
}

static bool relax(Ctx &ctx, int pass, InputSection &sec) {
  const uint64_t secAddr = sec.getVA();
  const MutableArrayRef<Relocation> relocs = sec.relocs();
  RelaxAux &aux = *sec.relaxAux();
  bool changed = false;
  ArrayRef<SymbolAnchor> sa = ArrayRef(aux.anchors);
  uint64_t delta = 0;
  bool tlsdescRelax = false, toLeShortForm = false;

  std::fill_n(aux.relocTypes.get(), relocs.size(), R_RISCV_NONE);
  aux.writes.clear();
  for (auto [i, r] : llvm::enumerate(relocs)) {
    const uint64_t loc = secAddr + r.offset - delta;
    uint32_t &cur = aux.relocDeltas[i], remove = 0;
    switch (r.type) {
    case R_RISCV_ALIGN: {
      const uint64_t nextLoc = loc + r.addend;
      const uint64_t align = PowerOf2Ceil(r.addend + 2);
      // All bytes beyond the alignment boundary should be removed.
      remove = nextLoc - ((loc + align - 1) & -align);
      // If we can't satisfy this alignment, we've found a bad input.
      if (LLVM_UNLIKELY(static_cast<int32_t>(remove) < 0)) {
        Err(ctx) << getErrorLoc(ctx, (const uint8_t *)loc)
                 << "insufficient padding bytes for " << r.type << ": "
                 << r.addend
                 << " bytes available "
                    "for requested alignment of "
                 << align << " bytes";
        remove = 0;
      }
      break;
    }
    case R_RISCV_CALL:
    case R_RISCV_CALL_PLT:
      // Prevent oscillation between states by disallowing the increment of
      // `remove` after a few passes. The previous `remove` value is
      // `cur-delta`.
      if (relaxable(relocs, i)) {
        remove = pass < 4 ? 6 : cur - delta;
        relaxCall(ctx, sec, i, loc, r, remove);
      }
      break;
    case R_RISCV_TPREL_HI20:
    case R_RISCV_TPREL_ADD:
    case R_RISCV_TPREL_LO12_I:
    case R_RISCV_TPREL_LO12_S:
      if (relaxable(relocs, i))
        relaxTlsLe(ctx, sec, i, loc, r, remove);
      break;
    case R_RISCV_HI20:
    case R_RISCV_LO12_I:
    case R_RISCV_LO12_S:
      if (relaxable(relocs, i))
        relaxHi20Lo12(ctx, sec, i, loc, r, remove);
      break;
    case R_RISCV_TLSDESC_HI20:
      // For TLSDESC=>LE, we can use the short form if hi20 is zero.
      tlsdescRelax = relaxable(relocs, i);
      toLeShortForm = tlsdescRelax && r.expr == R_TPREL &&
                      !hi20(r.sym->getVA(ctx, r.addend));
      [[fallthrough]];
    case R_RISCV_TLSDESC_LOAD_LO12:
      // For TLSDESC=>LE/IE, AUIPC and L[DW] are removed if relaxable.
      if (tlsdescRelax && r.expr != R_TLSDESC_PC)
        remove = 4;
      break;
    case R_RISCV_TLSDESC_ADD_LO12:
      if (toLeShortForm)
        remove = 4;
      break;
    }

    // For all anchors whose offsets are <= r.offset, they are preceded by
    // the previous relocation whose `relocDeltas` value equals `delta`.
    // Decrease their st_value and update their st_size.
    for (; sa.size() && sa[0].offset <= r.offset; sa = sa.slice(1)) {
      if (sa[0].end)
        sa[0].d->size = sa[0].offset - delta - sa[0].d->value;
      else
        sa[0].d->value = sa[0].offset - delta;
    }
    delta += remove;
    if (delta != cur) {
      cur = delta;
      changed = true;
    }
  }

  for (const SymbolAnchor &a : sa) {
    if (a.end)
      a.d->size = a.offset - delta - a.d->value;
    else
      a.d->value = a.offset - delta;
  }
  // Inform assignAddresses that the size has changed.
  if (!isUInt<32>(delta))
    Err(ctx) << "section size decrease is too large: " << delta;
  sec.size = aux.origSize - delta;
  return changed;
}

// When relaxing just R_RISCV_ALIGN, relocDeltas is usually changed only once in
// the absence of a linker script. For call and load/store R_RISCV_RELAX, code
// shrinkage may reduce displacement and make more relocations eligible for
// relaxation. Code shrinkage may increase displacement to a call/load/store
// target at a higher fixed address, invalidating an earlier relaxation. Any
// change in section sizes can have cascading effect and require another
// relaxation pass.
bool RISCV::relaxOnce(int pass) const {
  llvm::TimeTraceScope timeScope("RISC-V relaxOnce");
  if (pass == 0)
    initSymbolAnchors(ctx);

  SmallVector<InputSection *, 0> storage;
  bool changed = false;
  for (OutputSection *osec : ctx.outputSections) {
    if (!(osec->flags & SHF_EXECINSTR))
      continue;
    for (InputSection *sec : getInputSections(*osec, storage))
      if (sec->relaxAux())
        changed |= relax(ctx, pass, *sec);
  }
  return changed;
}

// If the section alignment is >= 4, advance `dot` to insert NOPs and synthesize
// an ALIGN relocation. Otherwise, return false to use default handling.
bool RISCV::synthesizeAlignForInput(uint64_t &dot, InputSection *sec) {
  SmallVector<Elf_Rela, 0> storage;
  ArrayRef<Elf_Rela> rels = sec->relas(storage);
  if (!baseSec) {
    // Record the first input section with RELAX relocations. We will synthesize
    // ALIGN relocations here.
    for (auto rel : rels) {
      if (rel.getType(false) == R_RISCV_RELAX) {
        baseSec = sec;
        break;
      }
    }
  } else if (sec->addralign() >= 4) {
    // If the alignment is > 4, synthesize an ALIGN unless an ALIGN relocation
    // at offset 0 already guarantees `addralign`. Note: A weaker ALIGN at
    // offset 0 from older assemblers do not suppress synthesis (e.g.
    // `.p2align 2; .option norelax; nop; .p2align 3` does not suppress
    // synthesized `.p2align 3`).
    bool covered = llvm::any_of(rels, [&](const Elf_Rela &rel) {
      if (rel.r_offset != 0 || rel.getType(false) != R_RISCV_ALIGN)
        return false;
      return !sec->implicitAddends &&
             uint64_t(rel.r_addend) >= sec->addralign() - 2;
    });
    if (!covered) {
      synthesizedAligns.emplace_back(dot - baseSec->getVA(),
                                     sec->addralign() - 2);
      dot += sec->addralign() - 2;
      return true;
    }
  }
  return false;
}

// Finalize the relocation section by appending synthesized ALIGN relocations
// after processing all input sections.
template <class ELFT> void RISCV::finalizeSynthesizeAligns() {
  // rels is read from the file, so rewrite the relocation section in place.
  auto *f = cast<ObjFile>(baseSec->file);
  auto *relSec = f->getSections()[baseSec->relSecIdx];
  SmallVector<Elf_Rela, 0> storage;
  ArrayRef<Elf_Rela> rels = baseSec->relas(storage);
  baseSec = nullptr;

  // Allocate buffer for original and synthesized relocations in RELA format.
  // If CREL is used, OutputSection::finalizeNonAllocCrel will convert RELA to
  // CREL.
  auto newSize = rels.size() + synthesizedAligns.size();
  auto *relas = makeThreadLocalN<typename ELFT::Rela>(newSize);
  relSec->size = newSize * sizeof(typename ELFT::Rela);
  relSec->content_ = reinterpret_cast<uint8_t *>(relas);
  relSec->type = SHT_RELA;
  // Copy original relocations to the new buffer, potentially converting CREL to
  // RELA.
  for (auto [i, r] : llvm::enumerate(rels)) {
    relas[i].r_offset = r.r_offset;
    relas[i].setSymbolAndType(r.getSymbol(0), r.getType(0), false);
    relas[i].r_addend = r.r_addend;
  }
  // Append synthesized ALIGN relocations to the buffer.
  for (auto [i, r] : llvm::enumerate(synthesizedAligns)) {
    auto &rela = relas[rels.size() + i];
    rela.r_offset = r.first;
    rela.setSymbolAndType(0, R_RISCV_ALIGN, false);
    rela.r_addend = r.second;
  }
  synthesizedAligns.clear();
}

// Without linker relaxation enabled for a particular relocatable file or
// section, the assembler will not generate R_RISCV_ALIGN relocations for
// alignment directives. This becomes problematic in a two-stage linking
// process: ld -r a.o b.o -o ab.o; ld ab.o -o ab. This function synthesizes an
// R_RISCV_ALIGN relocation at section start when needed.
//
// When called with an input section (`sec` is not null): If the section
// alignment is >= 4, advance `dot` to insert NOPs and synthesize an ALIGN
// relocation.
//
// When called after all input sections are processed (`sec` is null): The
// output relocation section is updated with all the newly synthesized ALIGN
// relocations.
bool RISCV::synthesizeAlign(uint64_t &dot, InputSection *sec) {
  assert(ctx.arg.relocatable);
  if (sec)
    return synthesizeAlignForInput(dot, sec);
  if (baseSec) {
    if (ctx.arg.is64)
      finalizeSynthesizeAligns<ELF64LE>();
    else
      finalizeSynthesizeAligns<ELF32LE>();
  }
  return false;
}

void RISCV::finalizeRelax(int passes) const {
  llvm::TimeTraceScope timeScope("Finalize RISC-V relaxation");
  Log(ctx) << "relaxation passes: " << passes;
  SmallVector<InputSection *, 0> storage;
  for (OutputSection *osec : ctx.outputSections) {
    if (!(osec->flags & SHF_EXECINSTR))
      continue;
    for (InputSection *sec : getInputSections(*osec, storage)) {
      if (!sec->relaxAux())
        continue;
      RelaxAux &aux = *sec->relaxAux();
      if (!aux.relocDeltas)
        continue;

      MutableArrayRef<Relocation> rels = sec->relocs();
      ArrayRef<uint8_t> old(sec->content_, aux.origSize);
      size_t newSize = old.size() - aux.relocDeltas[rels.size() - 1];
      size_t writesIdx = 0;
      uint8_t *p = ctx.bAlloc.Allocate<uint8_t>(newSize);
      uint64_t offset = 0;
      int64_t delta = 0;
      sec->content_ = p;
      sec->size = newSize;

      // Update section content: remove NOPs for R_RISCV_ALIGN and rewrite
      // instructions for relaxed relocations.
      for (size_t i = 0, e = rels.size(); i != e; ++i) {
        uint32_t remove = aux.relocDeltas[i] - delta;
        delta = aux.relocDeltas[i];
        if (remove == 0 && aux.relocTypes[i] == R_RISCV_NONE)
          continue;

        // Copy from last location to the current relocated location.
        const Relocation &r = rels[i];
        uint64_t size = r.offset - offset;
        memcpy(p, old.data() + offset, size);
        p += size;

        // For R_RISCV_ALIGN, we will place `offset` in a location (among NOPs)
        // to satisfy the alignment requirement. If both `remove` and r.addend
        // are multiples of 4, it is as if we have skipped some NOPs. Otherwise
        // we are in the middle of a 4-byte NOP, and we need to rewrite the NOP
        // sequence.
        int64_t skip = 0;
        if (r.type == R_RISCV_ALIGN) {
          if (remove % 4 || r.addend % 4) {
            skip = r.addend - remove;
            int64_t j = 0;
            for (; j + 4 <= skip; j += 4)
              write32le(p + j, 0x00000013); // nop
            if (j != skip) {
              assert(j + 2 == skip);
              write16le(p + j, 0x0001); // c.nop
            }
          }
        } else if (RelType newType = aux.relocTypes[i]) {
          switch (newType) {
          case INTERNAL_R_RISCV_GPREL_I:
          case INTERNAL_R_RISCV_GPREL_S:
          case INTERNAL_R_RISCV_X0REL_I:
          case INTERNAL_R_RISCV_X0REL_S:
            break;
          case R_RISCV_RELAX:
            // Used by relaxTlsLe to indicate the relocation is ignored.
            break;
          case R_RISCV_RVC_JUMP:
            skip = 2;
            write16le(p, aux.writes[writesIdx++]);
            break;
          case R_RISCV_JAL:
            skip = 4;
            write32le(p, aux.writes[writesIdx++]);
            break;
          case R_RISCV_32:
            // Used by relaxTlsLe to write a uint32_t then suppress the handling
            // in relocateAlloc.
            skip = 4;
            write32le(p, aux.writes[writesIdx++]);
            aux.relocTypes[i] = R_RISCV_NONE;
            break;
          default:
            llvm_unreachable("unsupported type");
          }
        }

        p += skip;
        offset = r.offset + skip + remove;
      }
      memcpy(p, old.data() + offset, old.size() - offset);

      // Subtract the previous relocDeltas value from the relocation offset.
      // For a pair of R_RISCV_CALL/R_RISCV_RELAX with the same offset, decrease
      // their r_offset by the same delta.
      delta = 0;
      for (size_t i = 0, e = rels.size(); i != e;) {
        uint64_t cur = rels[i].offset;
        do {
          rels[i].offset -= delta;
          if (aux.relocTypes[i] != R_RISCV_NONE)
            rels[i].type = aux.relocTypes[i];
        } while (++i != e && rels[i].offset == cur);
        delta = aux.relocDeltas[i - 1];
      }
    }
  }
}

namespace {
// Representation of the merged .riscv.attributes input sections. The psABI
// specifies merge policy for attributes. E.g. if we link an object without an
// extension with an object with the extension, the output Tag_RISCV_arch shall
// contain the extension. Some tools like objdump parse .riscv.attributes and
// disabling some instructions if the first Tag_RISCV_arch does not contain an
// extension.
class RISCVAttributesSection final : public SyntheticSection {
public:
  RISCVAttributesSection(Ctx &ctx)
      : SyntheticSection(ctx, ".riscv.attributes", SHT_RISCV_ATTRIBUTES, 0, 1) {
  }

  size_t getSize() const override { return size; }
  void writeTo(uint8_t *buf) override;

  static constexpr StringRef vendor = "riscv";
  DenseMap<unsigned, unsigned> intAttr;
  DenseMap<unsigned, StringRef> strAttr;
  size_t size = 0;
};
} // namespace

static void mergeArch(Ctx &ctx, RISCVISAUtils::OrderedExtensionMap &mergedExts,
                      unsigned &mergedXlen, const InputSection *sec,
                      StringRef s) {
  auto maybeInfo = RISCVISAInfo::parseNormalizedArchString(s);
  if (!maybeInfo) {
    Err(ctx) << sec << ": " << s << ": " << maybeInfo.takeError();
    return;
  }

  // Merge extensions.
  RISCVISAInfo &info = **maybeInfo;
  if (mergedExts.empty()) {
    mergedExts = info.getExtensions();
    mergedXlen = info.getXLen();
  } else {
    for (const auto &ext : info.getExtensions()) {
      auto p = mergedExts.insert(ext);
      if (!p.second) {
        if (std::tie(p.first->second.Major, p.first->second.Minor) <
            std::tie(ext.second.Major, ext.second.Minor))
          p.first->second = ext.second;
      }
    }
  }
}

static void mergeAtomic(Ctx &ctx, DenseMap<unsigned, unsigned>::iterator it,
                        const InputSection *oldSection,
                        const InputSection *newSection,
                        RISCVAttrs::RISCVAtomicAbiTag oldTag,
                        RISCVAttrs::RISCVAtomicAbiTag newTag) {
  using RISCVAttrs::RISCVAtomicAbiTag;
  // Same tags stay the same, and UNKNOWN is compatible with anything
  if (oldTag == newTag || newTag == RISCVAtomicAbiTag::UNKNOWN)
    return;

  auto reportAbiError = [&]() {
    Err(ctx) << "atomic abi mismatch for " << oldSection->name() << "\n>>> "
             << oldSection << ": atomic_abi=" << static_cast<unsigned>(oldTag)
             << "\n>>> " << newSection
             << ": atomic_abi=" << static_cast<unsigned>(newTag);
  };

  auto reportUnknownAbiError = [&](const InputSection *section,
                                   RISCVAtomicAbiTag tag) {
    switch (tag) {
    case RISCVAtomicAbiTag::UNKNOWN:
    case RISCVAtomicAbiTag::A6C:
    case RISCVAtomicAbiTag::A6S:
    case RISCVAtomicAbiTag::A7:
      return;
    };
    Err(ctx) << "unknown atomic abi for " << section->name() << "\n>>> "
             << section << ": atomic_abi=" << static_cast<unsigned>(tag);
  };
  switch (oldTag) {
  case RISCVAtomicAbiTag::UNKNOWN:
    it->getSecond() = static_cast<unsigned>(newTag);
    return;
  case RISCVAtomicAbiTag::A6C:
    switch (newTag) {
    case RISCVAtomicAbiTag::A6S:
      it->getSecond() = static_cast<unsigned>(RISCVAtomicAbiTag::A6C);
      return;
    case RISCVAtomicAbiTag::A7:
      reportAbiError();
      return;
    case RISCVAttrs::RISCVAtomicAbiTag::UNKNOWN:
    case RISCVAttrs::RISCVAtomicAbiTag::A6C:
      return;
    };
    break;

  case RISCVAtomicAbiTag::A6S:
    switch (newTag) {
    case RISCVAtomicAbiTag::A6C:
      it->getSecond() = static_cast<unsigned>(RISCVAtomicAbiTag::A6C);
      return;
    case RISCVAtomicAbiTag::A7:
      it->getSecond() = static_cast<unsigned>(RISCVAtomicAbiTag::A7);
      return;
    case RISCVAttrs::RISCVAtomicAbiTag::UNKNOWN:
    case RISCVAttrs::RISCVAtomicAbiTag::A6S:
      return;
    };
    break;

  case RISCVAtomicAbiTag::A7:
    switch (newTag) {
    case RISCVAtomicAbiTag::A6S:
      it->getSecond() = static_cast<unsigned>(RISCVAtomicAbiTag::A7);
      return;
    case RISCVAtomicAbiTag::A6C:
      reportAbiError();
      return;
    case RISCVAttrs::RISCVAtomicAbiTag::UNKNOWN:
    case RISCVAttrs::RISCVAtomicAbiTag::A7:
      return;
    };
    break;
  };

  // If we get here, then we have an invalid tag, so report it.
  // Putting these checks at the end allows us to only do these checks when we
  // need to, since this is expected to be a rare occurrence.
  reportUnknownAbiError(oldSection, oldTag);
  reportUnknownAbiError(newSection, newTag);
}

static RISCVAttributesSection *
mergeAttributesSection(Ctx &ctx,
                       const SmallVector<InputSection *, 0> &sections) {
  using RISCVAttrs::RISCVAtomicAbiTag;
  RISCVISAUtils::OrderedExtensionMap exts;
  const InputSection *firstStackAlign = nullptr;
  const InputSection *firstAtomicAbi = nullptr;
  unsigned firstStackAlignValue = 0, xlen = 0;
  bool hasArch = false;

  ctx.in.riscvAttributes = std::make_unique<RISCVAttributesSection>(ctx);
  auto &merged = static_cast<RISCVAttributesSection &>(*ctx.in.riscvAttributes);

  // Collect all tags values from attributes section.
  const auto &attributesTags = RISCVAttrs::getRISCVAttributeTags();
  for (const InputSection *sec : sections) {
    RISCVAttributeParser parser;
    if (Error e = parser.parse(sec->content(), llvm::endianness::little))
      Warn(ctx) << sec << ": " << std::move(e);
    for (const auto &tag : attributesTags) {
      switch (RISCVAttrs::AttrType(tag.attr)) {
        // Integer attributes.
      case RISCVAttrs::STACK_ALIGN:
        if (auto i = parser.getAttributeValue(tag.attr)) {
          auto r = merged.intAttr.try_emplace(tag.attr, *i);
          if (r.second) {
            firstStackAlign = sec;
            firstStackAlignValue = *i;
          } else if (r.first->second != *i) {
            Err(ctx) << sec << " has stack_align=" << *i << " but "
                     << firstStackAlign
                     << " has stack_align=" << firstStackAlignValue;
          }
        }
        continue;
      case RISCVAttrs::UNALIGNED_ACCESS:
        if (auto i = parser.getAttributeValue(tag.attr))
          merged.intAttr[tag.attr] |= *i;
        continue;

        // String attributes.
      case RISCVAttrs::ARCH:
        if (auto s = parser.getAttributeString(tag.attr)) {
          hasArch = true;
          mergeArch(ctx, exts, xlen, sec, *s);
        }
        continue;

        // Attributes which use the default handling.
      case RISCVAttrs::PRIV_SPEC:
      case RISCVAttrs::PRIV_SPEC_MINOR:
      case RISCVAttrs::PRIV_SPEC_REVISION:
        break;

      case RISCVAttrs::AttrType::ATOMIC_ABI:
        if (auto i = parser.getAttributeValue(tag.attr)) {
          auto r = merged.intAttr.try_emplace(tag.attr, *i);
          if (r.second)
            firstAtomicAbi = sec;
          else
            mergeAtomic(ctx, r.first, firstAtomicAbi, sec,
                        static_cast<RISCVAtomicAbiTag>(r.first->getSecond()),
                        static_cast<RISCVAtomicAbiTag>(*i));
        }
        continue;
      }

      // Fallback for deprecated priv_spec* and other unknown attributes: retain
      // the attribute if all input sections agree on the value. GNU ld uses 0
      // and empty strings as default values which are not dumped to the output.
      // TODO Adjust after resolution to
      // https://github.com/riscv-non-isa/riscv-elf-psabi-doc/issues/352
      if (tag.attr % 2 == 0) {
        if (auto i = parser.getAttributeValue(tag.attr)) {
          auto r = merged.intAttr.try_emplace(tag.attr, *i);
          if (!r.second && r.first->second != *i)
            r.first->second = 0;
        }
      } else if (auto s = parser.getAttributeString(tag.attr)) {
        auto r = merged.strAttr.try_emplace(tag.attr, *s);
        if (!r.second && r.first->second != *s)
          r.first->second = {};
      }
    }
  }

  if (hasArch && xlen != 0) {
    if (auto result = RISCVISAInfo::createFromExtMap(xlen, exts)) {
      merged.strAttr.try_emplace(RISCVAttrs::ARCH,
                                 ctx.saver.save((*result)->toString()));
    } else {
      Err(ctx) << result.takeError();
    }
  }

  // The total size of headers: format-version [ <section-length> "vendor-name"
  // [ <file-tag> <size>.
  size_t size = 5 + merged.vendor.size() + 1 + 5;
  for (auto &attr : merged.intAttr)
    if (attr.second != 0)
      size += getULEB128Size(attr.first) + getULEB128Size(attr.second);
  for (auto &attr : merged.strAttr)
    if (!attr.second.empty())
      size += getULEB128Size(attr.first) + attr.second.size() + 1;
  merged.size = size;
  return &merged;
}

void RISCVAttributesSection::writeTo(uint8_t *buf) {
  const size_t size = getSize();
  uint8_t *const end = buf + size;
  *buf = ELFAttrs::Format_Version;
  write32(ctx, buf + 1, size - 1);
  buf += 5;

  memcpy(buf, vendor.data(), vendor.size());
  buf += vendor.size() + 1;

  *buf = ELFAttrs::File;
  write32(ctx, buf + 1, end - buf);
  buf += 5;

  for (auto &attr : intAttr) {
    if (attr.second == 0)
      continue;
    buf += encodeULEB128(attr.first, buf);
    buf += encodeULEB128(attr.second, buf);
  }
  for (auto &attr : strAttr) {
    if (attr.second.empty())
      continue;
    buf += encodeULEB128(attr.first, buf);
    memcpy(buf, attr.second.data(), attr.second.size());
    buf += attr.second.size() + 1;
  }
}

void elf::mergeRISCVAttributesSections(Ctx &ctx) {
  // Find the first input SHT_RISCV_ATTRIBUTES; return if not found.
  size_t place =
      llvm::find_if(ctx.inputSections,
                    [](auto *s) { return s->type == SHT_RISCV_ATTRIBUTES; }) -
      ctx.inputSections.begin();
  if (place == ctx.inputSections.size())
    return;

  // Extract all SHT_RISCV_ATTRIBUTES sections into `sections`.
  SmallVector<InputSection *, 0> sections;
  llvm::erase_if(ctx.inputSections, [&](InputSection *s) {
    if (s->type != SHT_RISCV_ATTRIBUTES)
      return false;
    sections.push_back(s);
    return true;
  });

  // Add the merged section.
  ctx.inputSections.insert(ctx.inputSections.begin() + place,
                           mergeAttributesSection(ctx, sections));
}

namespace {
// Target-specific Dynamically Linked Storage (DLS) GOT relaxation hooks for
// RISC-V.
//
// The compiler marks eligible PIC GOT sequences with ordinary local `.L`
// labels linking three layers in the same InputSection:
//   1. Root `auipc Rd_hi, %got_pcrel_hi(sym)` (R_RISCV_GOT_HI20), labeled by a
//      local `.Ldls_got_hi*` label.
//   2. One or more GOT loads `ld`/`lw Rt_load, %pcrel_lo(.Ldls_got_hi*)(Rd_hi)`
//      (R_RISCV_PCREL_LO12_I), each labeled by a local `.Ldls_got_load*`
//      label. A single `auipc` may feed multiple GOT loads.
//   3. Dependent 32-bit I-type or S-type instructions using `Rt_load` as `rs1`
//      with `%dls_lo(.Ldls_got_load* + field_off)` (R_RISCV_DLS_LO12_I or
//      R_RISCV_DLS_LO12_S).
//
// Depending on the target symbol and linker flags, the generic DlsRelax driver
// resolves each group into one of three modes:
//   - DlsAnchor: Redirects the root `auipc` to a shared GOT[anchor_k] slot
//     holding `anchor_va + 2048` and encodes `delta + field_off - 2048` into
//     each dependent instruction's signed 12-bit immediate.
//   - UnrelaxedGot: Retains GOT[target] (`delta = 0`) and encodes the plain
//     `field_off` into each dependent instruction.
//   - NonDlsZeroGot: Eliminates the GOT entry and GOT load for non-SHF_DLS (or
//     -z nodls) local definitions by folding the sequence into direct
//     PC-relative `auipc` + 12-bit offset instructions (primary form) or
//     `auipc` + `addi` address materialization (secondary fallback).
class RISCVDlsRelaxHooks final : public DlsRelaxHooks {
public:
  RISCVDlsRelaxHooks() {
    // RISC-V I-type and S-type immediates are signed 12-bit integers in
    // [-2048, +2047]. Because intra-PT_DLS deltas `off(target) - off(anchor)`
    // are non-negative, biasing each shared anchor slot by +2048 (0x800) maps
    // offsets in [0, 4095] to biased immediates in [-2048, +2047], utilizing
    // the full 4 KiB window instead of wasting the negative half.
    anchorMaxSpan = 4095;
    anchorBias = 0x800;
    // RISC-V GOT loads carry R_RISCV_PCREL_LO12_I referencing the root `auipc`.
    // Suppress those relocations alongside the root R_RISCV_GOT_HI20 when
    // entering NonDlsZeroGot so standard relocateAlloc does not clobber the
    // rewritten instructions.
    suppressLoadRelocsForNonDls = true;
  }

  // Discover and validate all DLS relaxation groups in `sec`, linking each
  // R_RISCV_DLS_LO12_{I,S} dependent use back through its local `.L` load
  // marker and GOT load to the root `auipc` (R_RISCV_GOT_HI20).
  void buildSectionGroups(Ctx &ctx, InputSection &sec, size_t secIdx,
                          DlsRelaxState &state) const override {
    MutableArrayRef<Relocation> relocs = sec.relocs();
    ArrayRef<uint8_t> data = sec.content();

    // Index `auipc` (R_RISCV_GOT_HI20) and GOT load (R_RISCV_PCREL_LO12_I)
    // relocations by section offset so marker symbols resolve in O(1) time.
    DenseMap<uint64_t, size_t> hiRelAtOff;
    DenseMap<uint64_t, size_t> pcrelLoAtOff;
    for (size_t i = 0, e = relocs.size(); i != e; ++i) {
      if (relocs[i].type == R_RISCV_GOT_HI20)
        hiRelAtOff.try_emplace(relocs[i].offset, i);
      else if (relocs[i].type == R_RISCV_PCREL_LO12_I)
        pcrelLoAtOff.try_emplace(relocs[i].offset, i);
    }

    // Maps an `auipc` relocation index to its DlsGroupTree index (allowing
    // multiple GOT loads to share one `auipc` root), caches validated or
    // failed load nodes by offset, and tracks which R_RISCV_PCREL_LO12_I
    // relocations belong to a discovered group.
    DenseMap<size_t, uint32_t> treeForHiIdx;
    DenseMap<uint64_t, std::pair<uint32_t, uint32_t>> loadNodeAtOff;
    DenseSet<size_t> registeredLoadRelIdxs;

    // Resolve `loadOff` (from a local `.L` load marker) to its (treeIdx,
    // loadNodeIdx) pair, validating both the GOT load instruction and its
    // paired `auipc` root on first encounter. Returns {UINT32_MAX, UINT32_MAX}
    // on validation failure.
    auto getOrCreateLoadNode =
        [&](uint64_t loadOff, uint64_t errOff,
            const Symbol *loadSymForDiag) -> std::pair<uint32_t, uint32_t> {
      auto existing = loadNodeAtOff.find(loadOff);
      if (existing != loadNodeAtOff.end())
        return existing->second;

      auto loIt = pcrelLoAtOff.find(loadOff);
      if (loIt == pcrelLoAtOff.end() || loadOff + 4 > data.size()) {
        if (loadSymForDiag)
          Err(ctx) << sec.getLocation(errOff) << ": target '" << loadSymForDiag
                   << "' does not have an R_RISCV_PCREL_LO12_I GOT load";
        return {UINT32_MAX, UINT32_MAX};
      }

      // Validate the GOT load encoding: mask 0x707f isolates `funct3`
      // (bits [14:12]) and `opcode` (bits [6:0]). RV64 uses `ld` (LOAD 0x03,
      // funct3 0b011 -> 0x3003) and RV32 uses `lw` (LOAD 0x03, funct3 0b010
      // -> 0x2003). Extract `rd` (bits [11:7]) and `rs1` (bits [19:15]); a
      // load targeting x0 cannot hold a pointer.
      size_t loadRelIdx = loIt->second;
      const Relocation &loadRel = relocs[loadRelIdx];
      uint32_t loadInsn = read32le(data.data() + loadOff);
      uint32_t expectedLoadOpc = ctx.arg.is64 ? 0x3003u : 0x2003u;
      uint8_t rtLoad = (loadInsn >> 7) & 0x1fu;
      uint8_t rsLoad = (loadInsn >> 15) & 0x1fu;
      if (loadRel.addend != 0 || (loadInsn & 0x707fu) != expectedLoadOpc ||
          rtLoad == 0) {
        if (loadSymForDiag)
          Err(ctx) << sec.getLocation(errOff) << ": target '" << loadSymForDiag
                   << "' is not a valid pointer-sized GOT load instruction";
        return {UINT32_MAX, UINT32_MAX};
      }

      // Follow the R_RISCV_PCREL_LO12_I symbol to the local `.L` AUIPC marker
      // and verify it points to an `auipc` (opcode 0x17) in the same section
      // carrying R_RISCV_GOT_HI20 whose `rd` (bits [11:7]) feeds the GOT
      // load's `rs1`.
      auto *hiSym = dyn_cast_or_null<Defined>(loadRel.sym);
      if (!hiSym || !hiSym->isLocal() || hiSym->isSection() ||
          hiSym->section != &sec) {
        if (loadSymForDiag)
          Err(ctx) << sec.getLocation(loadOff)
                   << ": GOT load must reference a local AUIPC marker in the "
                      "same section";
        return {UINT32_MAX, UINT32_MAX};
      }
      uint64_t hiOff = hiSym->value;
      auto hiIt = hiRelAtOff.find(hiOff);
      if (hiIt == hiRelAtOff.end() || hiOff + 4 > data.size()) {
        if (loadSymForDiag)
          Err(ctx) << sec.getLocation(loadOff) << ": AUIPC marker '" << hiSym
                   << "' does not have an R_RISCV_GOT_HI20 relocation";
        return {UINT32_MAX, UINT32_MAX};
      }
      uint32_t hiInsn = read32le(data.data() + hiOff);
      uint8_t rdHi = (hiInsn >> 7) & 0x1fu;
      if ((hiInsn & 0x7fu) != 0x17u || rdHi == 0 || rdHi != rsLoad) {
        if (loadSymForDiag)
          Err(ctx) << sec.getLocation(loadOff)
                   << ": GOT load base register does not match AUIPC "
                      "destination";
        return {UINT32_MAX, UINT32_MAX};
      }

      // Create the root DlsGroupTree on the first GOT load for this `auipc`,
      // or attach to the existing tree when multiple loads share one `auipc`.
      size_t hiRelIdx = hiIt->second;
      const Relocation &hiRel = relocs[hiRelIdx];
      auto [tIt, inserted] = treeForHiIdx.try_emplace(hiRelIdx, 0);
      if (inserted) {
        uint32_t treeIdx = state.trees.size();
        tIt->second = treeIdx;

        DlsGroupTree tree;
        tree.sec = &sec;
        tree.secOrderIdx = secIdx;
        tree.rootRelocIdx = hiRelIdx;
        tree.origRootExpr = hiRel.expr;
        tree.target = hiRel.sym;
        tree.gotAddend = hiRel.addend;
        tree.rootReg = rdHi;
        tree.gotSym = hiRel.sym;

        state.trees.push_back(std::move(tree));
        state.secTrees[&sec].push_back(treeIdx);
      }

      uint32_t treeIdx = tIt->second;
      DlsGroupTree &tree = state.trees[treeIdx];
      uint32_t loadNodeIdx = tree.loads.size();
      DlsLoadNode load;
      load.labelOff = loadOff;
      load.loadRelocIdx = loadRelIdx;
      load.origLoadExpr = loadRel.expr;
      load.rPtr = rtLoad;
      tree.loads.push_back(std::move(load));

      registeredLoadRelIdxs.insert(loadRelIdx);
      std::pair<uint32_t, uint32_t> res{treeIdx, loadNodeIdx};
      loadNodeAtOff.try_emplace(loadOff, res);
      return res;
    };

    // Walk all R_RISCV_DLS_LO12_{I,S} relocations (tagged R_DLS_RELAX during
    // section scanning), bind each to its GOT load node, and validate its
    // instruction format and base register.
    for (size_t i = 0, e = relocs.size(); i != e; ++i) {
      Relocation &dep = relocs[i];
      if (dep.expr != R_DLS_RELAX)
        continue;
      // Clear R_DLS_RELAX so standard relocateAlloc skips this entry;
      // applyDlsRelaxations will patch the immediate field later.
      dep.expr = R_NONE;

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
      auto [treeIdx, loadNodeIdx] =
          getOrCreateLoadNode(loadSym->value, dep.offset, loadSym);
      if (treeIdx == UINT32_MAX) {
        // Memoize the invalid load offset so subsequent dependents targeting
        // the same broken marker do not emit duplicate diagnostics.
        loadNodeAtOff.try_emplace(loadSym->value,
                                  std::make_pair(UINT32_MAX, UINT32_MAX));
        continue;
      }
      if (!isInt<32>(dep.addend)) {
        Err(ctx) << sec.getLocation(dep.offset) << ": relocation " << dep.type
                 << " addend out of range: " << dep.addend;
        state.trees[treeIdx].valid = false;
        continue;
      }

      // Verify the dependent instruction is an uncompressed 32-bit encoding
      // whose opcode and funct3 match an instruction with a signed 12-bit byte
      // offset in the relocation's immediate field:
      //   - R_RISCV_DLS_LO12_S (S-type immediate in [31:25] and [11:7]):
      //     STORE (0x23: sb/sh/sw, plus sd on RV64) and STORE-FP (0x27:
      //     fsh/fsw/fsd/fsq, rejecting RVV vector stores vse*).
      //   - R_RISCV_DLS_LO12_I (I-type immediate in [31:20]):
      //     LOAD (0x03: lb/lh/lw/lbu/lhu, plus ld/lwu on RV64), LOAD-FP (0x07:
      //     flh/flw/fld/flq, rejecting RVV vector loads vle*), and OP-IMM
      //     (0x13: addi only, rejecting shifts, logic, and Zicbop prefetch.*).
      // All other encodings (including OP-IMM-32 addiw, JALR, and 16-bit
      // compressed instructions) are rejected to avoid corrupting non-offset
      // bitfields or applying DLS offsets to disallowed instructions.
      uint32_t insn = read32le(data.data() + dep.offset);
      uint32_t opcode = insn & 0x7fu;
      uint32_t funct3 = (insn >> 12) & 0x7u;
      bool validInsn = false;
      if (dep.type == R_RISCV_DLS_LO12_S) {
        switch (opcode) {
        case 0x23u:
          validInsn = funct3 <= (ctx.arg.is64 ? 3u : 2u);
          break;
        case 0x27u:
          validInsn = funct3 >= 1u && funct3 <= 4u;
          break;
        }
      } else {
        switch (opcode) {
        case 0x03u:
          validInsn =
              ctx.arg.is64 ? (funct3 <= 6u) : (funct3 <= 5u && funct3 != 3u);
          break;
        case 0x07u:
          validInsn = funct3 >= 1u && funct3 <= 4u;
          break;
        case 0x13u:
          validInsn = funct3 == 0u;
          break;
        }
      }
      if (!validInsn) {
        Err(ctx) << sec.getLocation(dep.offset) << ": invalid instruction for "
                 << dep.type;
        state.trees[treeIdx].valid = false;
        continue;
      }
      // Verify `rs1` (bits [19:15]) matches the GOT load's destination `rPtr`
      // so the dependent instruction genuinely addresses via the loaded slot.
      uint8_t rs1 = (insn >> 15) & 0x1fu;
      if (rs1 != state.trees[treeIdx].loads[loadNodeIdx].rPtr) {
        Err(ctx) << sec.getLocation(dep.offset) << ": relocation " << dep.type
                 << " base register does not match target GOT load destination";
        state.trees[treeIdx].valid = false;
        continue;
      }
      state.trees[treeIdx].loads[loadNodeIdx].deps.push_back(
          {i, dep.type, dep.addend, 0});
    }

    // Disqualify any tree whose `auipc` root is also referenced by an unmarked
    // R_RISCV_PCREL_LO12_{I,S}; redirecting or folding that `auipc` away from
    // GOT[target] would corrupt the unmarked user.
    if (!treeForHiIdx.empty()) {
      for (size_t i = 0, e = relocs.size(); i != e; ++i) {
        const Relocation &r = relocs[i];
        if ((r.type != R_RISCV_PCREL_LO12_I &&
             r.type != R_RISCV_PCREL_LO12_S) ||
            registeredLoadRelIdxs.contains(i))
          continue;
        if (auto *hiSym = dyn_cast_or_null<Defined>(r.sym))
          if (hiSym->isLocal() && hiSym->section == &sec)
            if (auto hiIt = hiRelAtOff.find(hiSym->value);
                hiIt != hiRelAtOff.end())
              if (auto tIt = treeForHiIdx.find(hiIt->second);
                  tIt != treeForHiIdx.end())
                state.trees[tIt->second].eligible = false;
      }
    }
  }

  // Report each recognized DLS GOT load's paired R_RISCV_PCREL_LO12_I site so
  // its local `.L` AUIPC marker is elided from final `.symtab` alongside the
  // R_RISCV_DLS_LO12_{I,S} load markers when no unrelated relocation uses it.
  void collectExtraMarkerRelocs(
      const DlsGroupTree &tree,
      llvm::function_ref<void(const InputSection *, size_t)> addSite)
      const override {
    for (const DlsLoadNode &load : tree.loads)
      addSite(tree.sec, load.loadRelocIdx);
  }

  // Pre-layout static filter for NonDlsZeroGot eligibility. Primary `auipc` +
  // `lo12` folding can absorb arbitrary 32-bit addends as long as all dependent
  // uses of each load fit within a single 4 KiB `hi20` window (span <= 4095),
  // whereas the secondary `auipc` + `addi` fallback handles wider spans when
  // every addend fits directly in signed 12 bits. Actual `hi20` alignment and
  // PC-relative reach are verified post-layout in canFoldNonDlsGroup.
  bool canStaticallyFoldNonDls(const DlsGroupTree &tree) const override {
    for (const DlsLoadNode &load : tree.loads) {
      if (load.deps.empty())
        continue;
      int64_t minA = load.deps[0].addend;
      int64_t maxA = minA;
      bool allInt12 = true;
      for (const DlsDepUse &dep : load.deps) {
        minA = std::min(minA, dep.addend);
        maxA = std::max(maxA, dep.addend);
        if (!isInt<12>(dep.addend))
          allInt12 = false;
      }
      if (!allInt12 && uint64_t(maxA - minA) > 4095)
        return false;
    }
    return true;
  }

  // Check whether `dep` can reach `target + dep.addend` from a biased
  // GOT[anchor_k] slot (`anchorVA + 0x800`) at intra-PT_DLS offset `delta`.
  // The encoded immediate is `(dep.addend + delta) - 0x800`, which must fit in
  // signed 12 bits [-2048, +2047] without signed addition overflow.
  bool canDepUseDlsDelta(const DlsDepUse &dep, int64_t delta) const override {
    int64_t finalOff = 0;
    if (llvm::AddOverflow(dep.addend, delta, finalOff))
      return false;
    return isInt<12>(finalOff - 0x800);
  }

  // Return the effective section-relative offset of `sec.relocs()[idx]`.
  // During address relaxation (`useRelaxDeltas == true`), RISC-V linker
  // relaxation tracks cumulative deleted bytes in `sec.relaxAux()->relocDeltas`
  // without mutating `relocs[i].offset` until finalizeRelax. Multiple
  // relocations can share an offset (e.g., an R_RISCV_RELAX paired with a
  // primary relocation), so walk back to the first relocation at `off` before
  // reading `relocDeltas[j - 1]`. After finalizeRelax (`useRelaxDeltas ==
  // false`), `relocs[idx].offset` already reflects the compacted section.
  static uint64_t getEffectiveRelocOffset(const InputSection &sec, size_t idx,
                                          bool useRelaxDeltas) {
    ArrayRef<Relocation> relocs = sec.relocs();
    uint64_t off = relocs[idx].offset;
    const RelaxAux *aux = useRelaxDeltas ? sec.relaxAux() : nullptr;
    if (!aux || !aux->relocDeltas)
      return off;
    size_t j = idx;
    while (j > 0 && relocs[j - 1].offset == off)
      --j;
    return j > 0 ? off - aux->relocDeltas[j - 1] : off;
  }

  // Check whether `tree` can use primary direct PC-relative folding:
  //   .Ldls_got_hi:   nop
  //   .Ldls_got_load: auipc rPtr, commonHi
  //   dep uses:       <op> ..., lo12(targetVA + addend - pcLoad)(rPtr)
  // Every dependent use of a load must share the same 20-bit signed `hi20`
  // (rounded with +0x800 for signed 12-bit `lo12` sign extension) relative to
  // that load's effective PC, and `commonHi` must fit in signed 20 bits (the
  // signed 32-bit `auipc` + `lo12` PC-relative range).
  static bool canFoldNonDlsPrimary(Ctx &ctx, const DlsGroupTree &tree,
                                   uint64_t secAddr, uint64_t targetVA,
                                   bool useRelaxDeltas) {
    const unsigned bits = ctx.arg.wordsize * 8;
    for (const DlsLoadNode &load : tree.loads) {
      uint64_t pcLoad =
          secAddr +
          getEffectiveRelocOffset(*tree.sec, load.loadRelocIdx, useRelaxDeltas);
      int64_t disp0 =
          SignExtend64((targetVA + load.deps[0].addend) - pcLoad, bits);
      int64_t commonHi = SignExtend64(uint64_t(disp0) + 0x800, bits) >> 12;
      if (!isInt<20>(commonHi))
        return false;
      for (const DlsDepUse &dep : load.deps) {
        int64_t disp = SignExtend64((targetVA + dep.addend) - pcLoad, bits);
        int64_t hi = SignExtend64(uint64_t(disp) + 0x800, bits) >> 12;
        if (hi != commonHi)
          return false;
      }
    }
    return true;
  }

  // Check whether `tree` can use the secondary `auipc` + `addi` PC-relative
  // fallback when dependent addends straddle a `hi20` rounding boundary:
  //   .Ldls_got_hi:   auipc rootReg, hi20(targetVA - pcHi)
  //   .Ldls_got_load: addi rPtr, rootReg, lo12(targetVA - pcHi)
  //   dep uses:       <op> ..., addend(rPtr)
  // Requires `hi20` relative to `pcHi` to fit in signed 20 bits and every
  // dependent addend to fit directly in signed 12 bits.
  static bool canFoldNonDlsSecondary(Ctx &ctx, const DlsGroupTree &tree,
                                     uint64_t secAddr, uint64_t targetVA,
                                     bool useRelaxDeltas) {
    const unsigned bits = ctx.arg.wordsize * 8;
    uint64_t hiOff =
        getEffectiveRelocOffset(*tree.sec, tree.rootRelocIdx, useRelaxDeltas);
    int64_t dispHi = SignExtend64(targetVA - (secAddr + hiOff), bits);
    int64_t hi = SignExtend64(uint64_t(dispHi) + 0x800, bits) >> 12;
    if (!isInt<20>(hi))
      return false;
    for (const DlsLoadNode &load : tree.loads)
      for (const DlsDepUse &dep : load.deps)
        if (!isInt<12>(dep.addend))
          return false;
    return true;
  }

  // Verify PC-relative reachability during address relaxation, applying
  // pending `relocDeltas` so effective `auipc` PCs reflect shrunk code sizes.
  bool canFoldNonDlsGroup(Ctx &ctx, const DlsGroupTree &tree, uint64_t secAddr,
                          uint64_t targetVA) const override {
    return canFoldNonDlsPrimary(ctx, tree, secAddr, targetVA,
                                /*useRelaxDeltas=*/true) ||
           canFoldNonDlsSecondary(ctx, tree, secAddr, targetVA,
                                  /*useRelaxDeltas=*/true);
  }

  // Patch dependent R_RISCV_DLS_LO12_{I,S} instructions for DlsAnchor and
  // UnrelaxedGot groups (and for the dependent uses of the secondary non-DLS
  // fallback). For DlsAnchor, finalizeDlsGotAndSentinel has already redirected
  // the root `auipc` relocation to `tree.gotSym` (GOT[anchor_k]), so standard
  // relocateAlloc has already patched the `auipc` and GOT load; we only write
  // the biased signed 12-bit offset `(delta + addend - 0x800)` (or plain
  // `addend` when unrelaxed) into each dependent instruction.
  void applyGotOrAnchorGroup(Ctx &ctx, const DlsGroupTree &tree,
                             uint8_t *buf) const override {
    ArrayRef<Relocation> relocs = tree.sec->relocs();
    for (const DlsLoadNode &load : tree.loads) {
      for (const DlsDepUse &dep : load.deps) {
        uint64_t depOff = relocs[dep.relocIdx].offset;
        uint8_t *loc = buf + depOff;
        int64_t sum = 0;
        if (llvm::AddOverflow(dep.addend, tree.delta, sum)) {
          Err(ctx) << tree.sec->getLocation(depOff) << ": relocation "
                   << dep.type << " offset overflow";
          continue;
        }
        int64_t imm =
            tree.mode == DlsGroupMode::DlsAnchor ? (sum - 0x800) : dep.addend;
        if (!isInt<12>(imm)) {
          Err(ctx) << tree.sec->getLocation(depOff) << ": relocation "
                   << dep.type << " out of range: " << imm;
          continue;
        }
        uint32_t insn = read32le(loc);
        if (dep.type == R_RISCV_DLS_LO12_I) {
          // Fold a zero-offset self-`addi r, r, 0` (opcode 0x13, funct3 0b000,
          // rd == rs1) to canonical `nop` (0x00000013 = `addi x0, x0, 0`) to
          // remove the redundant register dependency.
          if (ctx.arg.relax && ctx.arg.zDlsRelax && imm == 0 &&
              (insn & 0x707fu) == 0x0013u &&
              ((insn >> 7) & 0x1fu) == ((insn >> 15) & 0x1fu)) {
            write32le(loc, 0x00000013u); // nop
            continue;
          }
          // Insert signed 12-bit immediate into I-type bits [31:20].
          write32le(loc, setLO12_I(insn, uint32_t(imm) & 0xfffu));
        } else {
          // Split signed 12-bit immediate into S-type bits [31:25] and [11:7].
          write32le(loc, setLO12_S(insn, uint32_t(imm) & 0xfffu));
        }
      }
    }
  }

  // Rewrite a NonDlsZeroGot group into direct PC-relative instructions after
  // finalizeRelax has compacted section offsets (`useRelaxDeltas == false`).
  void applyNonDlsZeroGotGroup(Ctx &ctx, const DlsGroupTree &tree,
                               uint64_t secAddr, uint8_t *buf) const override {
    ArrayRef<Relocation> relocs = tree.sec->relocs();
    uint64_t targetVA = tree.target->getVA(ctx, 0);
    bool usePrimary = canFoldNonDlsPrimary(ctx, tree, secAddr, targetVA,
                                           /*useRelaxDeltas=*/false);
    if (!usePrimary && !canFoldNonDlsSecondary(ctx, tree, secAddr, targetVA,
                                               /*useRelaxDeltas=*/false)) {
      Err(ctx) << tree.sec->getLocation(relocs[tree.rootRelocIdx].offset)
               << ": DLS non-DLS PC-relative relaxation out of range for '"
               << tree.target << "'; link with -z nodls-relax";
      return;
    }

    const unsigned bits = ctx.arg.wordsize * 8;
    uint64_t hiOff = relocs[tree.rootRelocIdx].offset;
    if (usePrimary) {
      // Primary direct fold: neutralize the original `auipc` at the hi marker
      // with `nop`, rewrite each GOT load at the load marker into
      // `auipc rPtr, commonHi` (opcode 0x17, rd = rPtr, imm[31:12] = commonHi),
      // and encode the residual signed 12-bit `lo` into each dependent use.
      write32le(buf + hiOff, 0x00000013u); // nop
      for (const DlsLoadNode &load : tree.loads) {
        uint64_t loadOff = relocs[load.loadRelocIdx].offset;
        uint64_t pcLoad = secAddr + loadOff;
        int64_t disp0 =
            SignExtend64((targetVA + load.deps[0].addend) - pcLoad, bits);
        int64_t commonHi = SignExtend64(uint64_t(disp0) + 0x800, bits) >> 12;
        write32le(buf + loadOff,
                  0x17u | (uint32_t(load.rPtr) << 7) |
                      (uint32_t(commonHi & 0xfffff) << 12)); // auipc Rt, hi20

        for (const DlsDepUse &dep : load.deps) {
          uint64_t depOff = relocs[dep.relocIdx].offset;
          uint8_t *loc = buf + depOff;
          int64_t disp = SignExtend64((targetVA + dep.addend) - pcLoad, bits);
          int64_t lo = disp - (uint64_t(commonHi) << 12);
          uint32_t insn = read32le(loc);
          if (dep.type == R_RISCV_DLS_LO12_I) {
            // Fold zero-offset self-`addi r, r, 0` (e.g., an address-escape
            // materialization whose target is page-aligned) to `nop`.
            if (lo == 0 && (insn & 0x707fu) == 0x0013u &&
                ((insn >> 7) & 0x1fu) == ((insn >> 15) & 0x1fu)) {
              write32le(loc, 0x00000013u); // nop
              continue;
            }
            write32le(loc, setLO12_I(insn, uint32_t(lo) & 0xfffu));
          } else {
            write32le(loc, setLO12_S(insn, uint32_t(lo) & 0xfffu));
          }
        }
      }
    } else {
      // Secondary fallback: rewrite the hi marker `auipc` to
      // `auipc rootReg, hi20(target)` (opcode 0x17) and each load marker to
      // `addi rPtr, rootReg, lo12(target)` (opcode 0x13, funct3 0b000) to
      // materialize the exact target address in `rPtr`, then patch dependent
      // instructions with their plain `dep.addend` via applyGotOrAnchorGroup.
      int64_t dispHi = SignExtend64(targetVA - (secAddr + hiOff), bits);
      int64_t hi = SignExtend64(uint64_t(dispHi) + 0x800, bits) >> 12;
      int64_t lo = dispHi - (uint64_t(hi) << 12);
      write32le(buf + hiOff, 0x17u | (uint32_t(tree.rootReg) << 7) |
                                 (uint32_t(hi & 0xfffff) << 12));
      for (const DlsLoadNode &load : tree.loads) {
        uint64_t loadOff = relocs[load.loadRelocIdx].offset;
        write32le(buf + loadOff, 0x13u | (uint32_t(load.rPtr) << 7) |
                                     (uint32_t(tree.rootReg) << 15) |
                                     (uint32_t(lo & 0xfff) << 20));
      }
      applyGotOrAnchorGroup(ctx, tree, buf);
    }
  }
};
} // end anonymous namespace

const DlsRelaxHooks *RISCV::getDlsRelaxHooks() const {
  static const RISCVDlsRelaxHooks hooks;
  return &hooks;
}

void elf::setRISCVTargetInfo(Ctx &ctx) { ctx.target.reset(new RISCV(ctx)); }
