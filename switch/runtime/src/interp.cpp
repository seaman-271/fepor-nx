// SPDX-License-Identifier: GPL-2.0-or-later
// See interp.h. What an instruction does is spelled exactly as the recompiler
// spells it (crates/ppc-lift/src/ins.rs), with the same helpers from ppc.h.
#include "interp.h"

#include <bit>
#include <cmath>

#include "fepor/port_hooks.h"
#include "fepor/rt.h"

#pragma STDC FP_CONTRACT OFF

namespace fepor::rt {
namespace {

constexpr uint32_t kLoadContext = 0x80205a78u;   // OSLoadContext
constexpr uint32_t kWaitForRetrace = 0x802107a8u;  // VIWaitForRetrace
constexpr uint32_t kYield = 0x8020a51cu;           // OSYieldThread
// The two frame loops of the game (port_edits.txt): where the port decides whether
// this frame still waits for the display, and the call that waits.
constexpr uint32_t kPaceA = 0x8006e3dcu, kWaitA = 0x8006e448u;
constexpr uint32_t kPaceB = 0x8006e6b0u, kWaitB = 0x8006e71cu;

constexpr uint32_t mask(uint32_t mb, uint32_t me) {
    const uint32_t m = (~0u >> mb) & (~0u << (31 - me));
    return mb <= me ? m : ~((~0u >> (me + 1)) & (~0u << (32 - mb)));
}

/// One instruction that is not a branch.
void step(Context& c, uint32_t pc, uint32_t w) {
    uint8_t* const m = c.ram;
    uint32_t(&r)[32] = c.r;
    v2d(&f)[32] = c.f;
    CRF(&cr)[8] = c.cr;
    Xer& xer = c.xer;
    const uint32_t d = w >> 21 & 31, a = w >> 16 & 31, b = w >> 11 & 31, k = w >> 6 & 31;
    const uint32_t simm = (uint32_t)(int32_t)(int16_t)w, uimm = w & 0xFFFF;
    const bool rc = w & 1;
    const auto bad = [&] { unimplemented(c, pc, w); };
    const auto rc0to = [&](uint32_t v) {
        if (rc) cr[0] = rc0(v, xer.so);
    };
    const auto rc1 = [&] {
        const uint32_t v = c.fpscr;
        if (rc) cr[1] = CRF{(uint8_t)(v >> 31 & 1), (uint8_t)(v >> 30 & 1), (uint8_t)(v >> 29 & 1), (uint8_t)(v >> 28 & 1)};
    };
    const auto ea_d = [&] { return (a ? r[a] : 0) + simm; };
    const auto ea_x = [&] { return (a ? r[a] : 0) + r[b]; };

    switch (w >> 26) {
        case 3:  // twi
            if (d && tw_cond(d, r[a], simm)) trap(c, pc);
            return;
        case 4: {  // paired single
            const uint32_t x5 = w >> 1 & 31, x10 = w >> 1 & 0x3FF;
            const v2d A = f[a], B = f[b], C = f[k];
            switch (x5) {
                case 10: f[d] = v2d{round_single(pfadd(A.x, B.y)), C.y}; return rc1();
                case 11: f[d] = v2d{C.x, round_single(pfadd(A.x, B.y))}; return rc1();
                case 12: f[d] = ps_mul(A, C.xx); return rc1();
                case 13: f[d] = ps_mul(A, C.yy); return rc1();
                case 14: f[d] = ps_madd(A, C.xx, B); return rc1();
                case 15: f[d] = ps_madd(A, C.yy, B); return rc1();
                case 18: f[d] = ps_div(A, B); return rc1();
                case 20: f[d] = ps_sub(A, B); return rc1();
                case 21: f[d] = ps_add(A, B); return rc1();
                case 23: f[d] = v2d{fsel(A.x, B.x, C.x), fsel(A.y, B.y, C.y)}; return rc1();
                case 24: f[d] = ps_res(B); return rc1();
                case 25: f[d] = ps_mul(A, C); return rc1();
                case 26: f[d] = ps_rsqrte(B); return rc1();
                case 28: f[d] = ps_msub(A, C, B); return rc1();
                case 29: f[d] = ps_madd(A, C, B); return rc1();
                case 30: f[d] = neg_nonan(ps_msub(A, C, B)); return rc1();
                case 31: f[d] = neg_nonan(ps_madd(A, C, B)); return rc1();
                default: break;
            }
            if (x5 == 6 || x5 == 7) {  // indexed quantised loads and stores
                const uint32_t ea = ea_x(), gqr = c.spr[912 + (w >> 7 & 7)], one = w >> 10 & 1;
                if (x5 == 6) f[d] = psq_ld(m, ea, gqr, one);
                else psq_st(m, ea, gqr, one, f[d]);
                if (w >> 6 & 1) r[a] = ea;
                return;
            }
            switch (x10) {
                case 0:
                case 32: cr[d >> 2] = fcmp(A.x, B.x); return;
                case 64:
                case 96: cr[d >> 2] = fcmp(A.y, B.y); return;
                case 40: f[d] = -B; return rc1();
                case 72: f[d] = B; return rc1();
                case 136: f[d] = v2d{-std::fabs(B.x), -std::fabs(B.y)}; return rc1();
                case 264: f[d] = v2d{std::fabs(B.x), std::fabs(B.y)}; return rc1();
                case 528: f[d] = v2d{A.x, B.x}; return rc1();
                case 560: f[d] = v2d{A.x, B.y}; return rc1();
                case 592: f[d] = v2d{A.y, B.x}; return rc1();
                case 624: f[d] = v2d{A.y, B.y}; return rc1();
                case 1014: dcbz(m, ea_x()); return;
                default: return bad();
            }
        }
        case 7: r[d] = mullw(r[a], simm); return;
        case 8: r[d] = subfc(xer, r[a], simm); return;
        case 10: cr[d >> 2] = cmp_u(r[a], uimm, xer.so); return;
        case 11: cr[d >> 2] = cmp_s((int32_t)r[a], (int32_t)simm, xer.so); return;
        case 12: r[d] = addc(xer, r[a], simm); return;
        case 13:
            r[d] = addc(xer, r[a], simm);
            cr[0] = rc0(r[d], xer.so);
            return;
        case 14: r[d] = ea_d(); return;
        case 15: r[d] = (a ? r[a] : 0) + (uimm << 16); return;
        case 17: syscall(c, pc); return;
        case 19:  // condition register; the branches are handled by the caller
            switch (w >> 1 & 0x3FF) {
                case 0: cr[d >> 2] = cr[a >> 2]; return;
                case 150: return;  // isync
                default: break;
            }
            {
                const uint8_t x = crbit_get(cr, (int)a), y = crbit_get(cr, (int)b);
                uint8_t v;
                switch (w >> 1 & 0x3FF) {
                    case 33: v = !(x | y); break;
                    case 129: v = x & !y; break;
                    case 193: v = x ^ y; break;
                    case 225: v = !(x & y); break;
                    case 257: v = x & y; break;
                    case 289: v = !(x ^ y); break;
                    case 417: v = x | !y; break;
                    case 449: v = x | y; break;
                    default: return bad();
                }
                crbit_set(cr, (int)d, v);
                return;
            }
        case 20: {
            const uint32_t q = mask(k, w >> 1 & 31);
            r[a] = (rotl32(r[d], b) & q) | (r[a] & ~q);
            return rc0to(r[a]);
        }
        case 21: r[a] = rotl32(r[d], b) & mask(k, w >> 1 & 31); return rc0to(r[a]);
        case 23: r[a] = rotl32(r[d], r[b]) & mask(k, w >> 1 & 31); return rc0to(r[a]);
        case 24: r[a] = r[d] | uimm; return;
        case 25: r[a] = r[d] | uimm << 16; return;
        case 26: r[a] = r[d] ^ uimm; return;
        case 27: r[a] = r[d] ^ uimm << 16; return;
        case 28:
        case 29:
            r[a] = r[d] & ((w >> 26) == 29 ? uimm << 16 : uimm);
            cr[0] = rc0(r[a], xer.so);
            return;
        case 31: break;
        case 32: r[d] = ld32(m, ea_d()); return;
        case 33: { const uint32_t ea = r[a] + simm; r[d] = ld32(m, ea); r[a] = ea; return; }
        case 34: r[d] = ld8(m, ea_d()); return;
        case 35: { const uint32_t ea = r[a] + simm; r[d] = ld8(m, ea); r[a] = ea; return; }
        case 36: st32(m, ea_d(), r[d]); return;
        case 37: { const uint32_t ea = r[a] + simm; st32(m, ea, r[d]); r[a] = ea; return; }
        case 38: st8(m, ea_d(), (uint8_t)r[d]); return;
        case 39: { const uint32_t ea = r[a] + simm; st8(m, ea, (uint8_t)r[d]); r[a] = ea; return; }
        case 40: r[d] = ld16(m, ea_d()); return;
        case 41: { const uint32_t ea = r[a] + simm; r[d] = ld16(m, ea); r[a] = ea; return; }
        case 42: r[d] = extsh(ld16(m, ea_d())); return;
        case 43: { const uint32_t ea = r[a] + simm; r[d] = extsh(ld16(m, ea)); r[a] = ea; return; }
        case 44: st16(m, ea_d(), (uint16_t)r[d]); return;
        case 45: { const uint32_t ea = r[a] + simm; st16(m, ea, (uint16_t)r[d]); r[a] = ea; return; }
        case 46: { uint32_t ea = ea_d(); for (uint32_t i = d; i < 32; i++, ea += 4) r[i] = ld32(m, ea); return; }
        case 47: { uint32_t ea = ea_d(); for (uint32_t i = d; i < 32; i++, ea += 4) st32(m, ea, r[i]); return; }
        case 48: f[d] = fill(ldfs(m, ea_d())); return;
        case 49: { const uint32_t ea = r[a] + simm; f[d] = fill(ldfs(m, ea)); r[a] = ea; return; }
        case 50: f[d].x = ldfd(m, ea_d()); return;
        case 51: { const uint32_t ea = r[a] + simm; f[d].x = ldfd(m, ea); r[a] = ea; return; }
        case 52: stfs(m, ea_d(), f[d].x); return;
        case 53: { const uint32_t ea = r[a] + simm; stfs(m, ea, f[d].x); r[a] = ea; return; }
        case 54: stfd(m, ea_d(), f[d].x); return;
        case 55: { const uint32_t ea = r[a] + simm; stfd(m, ea, f[d].x); r[a] = ea; return; }
        case 56:
        case 57:
        case 60:
        case 61: {  // quantised loads and stores
            const uint32_t op = w >> 26, off = (uint32_t)((int32_t)(w << 20) >> 20);
            const uint32_t ea = (a ? r[a] : 0) + off, gqr = c.spr[912 + (w >> 12 & 7)], one = w >> 15 & 1;
            if (op < 60) f[d] = psq_ld(m, ea, gqr, one);
            else psq_st(m, ea, gqr, one, f[d]);
            if (op & 1) r[a] = ea;
            return;
        }
        case 59: {  // single precision
            const double A = f[a].x, B = f[b].x, C = f[k].x;
            double v;
            switch (w >> 1 & 31) {
                case 18: v = round_single(pfdiv(A, B)); break;
                case 20: v = round_single(pfsub(A, B)); break;
                case 21: v = round_single(pfadd(A, B)); break;
                case 24: v = fres(B); break;
                case 25: v = round_single(pfmul(A, force25(C))); break;
                case 28: v = round_single(pfmsub(A, force25(C), B)); break;
                case 29: v = round_single(pfmadd(A, force25(C), B)); break;
                case 30: v = neg_nonan(round_single(pfmsub(A, force25(C), B))); break;
                case 31: v = neg_nonan(round_single(pfmadd(A, force25(C), B))); break;
                default: return bad();
            }
            f[d] = fill(v);
            return rc1();
        }
        case 63: {  // double precision
            const double A = f[a].x, B = f[b].x, C = f[k].x;
            switch (w >> 1 & 31) {
                case 18: f[d].x = pfdiv(A, B); return rc1();
                case 20: f[d].x = pfsub(A, B); return rc1();
                case 21: f[d].x = pfadd(A, B); return rc1();
                case 23: f[d].x = fsel(A, B, C); return rc1();
                case 25: f[d].x = pfmul(A, C); return rc1();
                case 26: f[d].x = frsqrte(B); return rc1();
                case 28: f[d].x = pfmsub(A, C, B); return rc1();
                case 29: f[d].x = pfmadd(A, C, B); return rc1();
                case 30: f[d].x = neg_nonan(pfmsub(A, C, B)); return rc1();
                case 31: f[d].x = neg_nonan(pfmadd(A, C, B)); return rc1();
                default: break;
            }
            uint32_t& fpscr = c.fpscr;
            switch (w >> 1 & 0x3FF) {
                case 0:
                case 32: cr[d >> 2] = fcmp(A, B); return;
                case 12: f[d] = fill(round_single(B)); return rc1();
                case 14: f[d].x = fctiw(B, fpscr & 3); return rc1();
                case 15: f[d].x = fctiw(B, 1); return rc1();
                case 38: fpscr |= 0x80000000u >> d; return rc1();
                case 70: fpscr &= ~(0x80000000u >> d); return rc1();
                case 40: f[d].x = -B; return rc1();
                case 72: f[d].x = B; return rc1();
                case 136: f[d].x = -std::fabs(B); return rc1();
                case 264: f[d].x = std::fabs(B); return rc1();
                case 64: {
                    const uint32_t v = fpscr >> (28 - 4 * (a >> 2)) & 0xF;
                    cr[d >> 2] = CRF{(uint8_t)(v >> 3 & 1), (uint8_t)(v >> 2 & 1), (uint8_t)(v >> 1 & 1), (uint8_t)(v & 1)};
                    return;
                }
                case 134: {
                    const uint32_t s = 28 - 4 * (d >> 2);
                    fpscr = (fpscr & ~(0xFu << s)) | (w >> 12 & 0xF) << s;
                    return rc1();
                }
                case 583: f[d].x = std::bit_cast<double>(0xFFF8000000000000ull | fpscr); return rc1();
                case 711: {
                    uint32_t q = 0;
                    for (uint32_t i = 0; i < 8; i++)
                        if (w >> 17 & (0x80u >> i)) q |= 0xFu << (28 - 4 * i);
                    fpscr = (fpscr & ~q) | ((uint32_t)std::bit_cast<uint64_t>(B) & q);
                    return rc1();
                }
                default: return bad();
            }
        }
        default: return bad();
    }

    // Primary opcode 31.
    const uint32_t x = w >> 1 & 0x3FF;
    const auto arith = [&](uint32_t v) {
        r[d] = v;
        rc0to(v);
    };
    const auto logic = [&](uint32_t v) {
        r[a] = v;
        rc0to(v);
    };
    switch (x) {
        case 0: cr[d >> 2] = cmp_s((int32_t)r[a], (int32_t)r[b], xer.so); return;
        case 32: cr[d >> 2] = cmp_u(r[a], r[b], xer.so); return;
        case 4:
            if (d && tw_cond(d, r[a], r[b])) trap(c, pc);
            return;
        case 266: return arith(r[a] + r[b]);
        case 266 + 512: return arith(add_o(xer, r[a], r[b]));
        case 40: return arith(r[b] - r[a]);
        case 40 + 512: return arith(subf_o(xer, r[a], r[b]));
        case 104: return arith(0u - r[a]);
        case 104 + 512: return arith(neg_o(xer, r[a]));
        case 235: return arith(mullw(r[a], r[b]));
        case 235 + 512: return arith(mullw_o(xer, r[a], r[b]));
        case 491: return arith(divw(r[a], r[b]));
        case 491 + 512: return arith(divw_o(xer, r[a], r[b]));
        case 459: return arith(divwu(r[a], r[b]));
        case 459 + 512: return arith(divwu_o(xer, r[a], r[b]));
        case 75: return arith(mulhw(r[a], r[b]));
        case 11: return arith(mulhwu(r[a], r[b]));
        case 10: return arith(addc(xer, r[a], r[b]));
        case 138: return arith(adde(xer, r[a], r[b]));
        case 202: return arith(addze(xer, r[a]));
        case 234: return arith(addme(xer, r[a]));
        case 8: return arith(subfc(xer, r[a], r[b]));
        case 136: return arith(subfe(xer, r[a], r[b]));
        case 200: return arith(subfze(xer, r[a]));
        case 232: return arith(subfme(xer, r[a]));
        case 28: return logic(r[d] & r[b]);
        case 60: return logic(r[d] & ~r[b]);
        case 444: return logic(r[d] | r[b]);
        case 412: return logic(r[d] | ~r[b]);
        case 316: return logic(r[d] ^ r[b]);
        case 476: return logic(~(r[d] & r[b]));
        case 124: return logic(~(r[d] | r[b]));
        case 284: return logic(~(r[d] ^ r[b]));
        case 954: return logic(extsb(r[d]));
        case 922: return logic(extsh(r[d]));
        case 26: return logic(cntlzw(r[d]));
        case 24: return logic(slw(r[d], r[b]));
        case 536: return logic(srw(r[d], r[b]));
        case 792: return logic(sraw(xer, r[d], r[b]));
        case 824: return logic(sraw(xer, r[d], b));

        case 23: r[d] = ld32(m, ea_x()); return;
        case 55: { const uint32_t ea = r[a] + r[b]; r[d] = ld32(m, ea); r[a] = ea; return; }
        case 87: r[d] = ld8(m, ea_x()); return;
        case 119: { const uint32_t ea = r[a] + r[b]; r[d] = ld8(m, ea); r[a] = ea; return; }
        case 279: r[d] = ld16(m, ea_x()); return;
        case 311: { const uint32_t ea = r[a] + r[b]; r[d] = ld16(m, ea); r[a] = ea; return; }
        case 343: r[d] = extsh(ld16(m, ea_x())); return;
        case 375: { const uint32_t ea = r[a] + r[b]; r[d] = extsh(ld16(m, ea)); r[a] = ea; return; }
        case 790: r[d] = ld16br(m, ea_x()); return;
        case 534: r[d] = ld32br(m, ea_x()); return;
        case 20: { const uint32_t ea = ea_x(); r[d] = ld32(m, ea); c.reserve_addr = ea; return; }
        case 151: st32(m, ea_x(), r[d]); return;
        case 183: { const uint32_t ea = r[a] + r[b]; st32(m, ea, r[d]); r[a] = ea; return; }
        case 215: st8(m, ea_x(), (uint8_t)r[d]); return;
        case 247: { const uint32_t ea = r[a] + r[b]; st8(m, ea, (uint8_t)r[d]); r[a] = ea; return; }
        case 407: st16(m, ea_x(), (uint16_t)r[d]); return;
        case 439: { const uint32_t ea = r[a] + r[b]; st16(m, ea, (uint16_t)r[d]); r[a] = ea; return; }
        case 918: st16br(m, ea_x(), (uint16_t)r[d]); return;
        case 662: st32br(m, ea_x(), r[d]); return;
        case 150:
            st32(m, ea_x(), r[d]);
            cr[0] = CRF{0, 0, 1, xer.so};
            return;

        case 535: f[d] = fill(ldfs(m, ea_x())); return;
        case 567: { const uint32_t ea = r[a] + r[b]; f[d] = fill(ldfs(m, ea)); r[a] = ea; return; }
        case 599: f[d].x = ldfd(m, ea_x()); return;
        case 631: { const uint32_t ea = r[a] + r[b]; f[d].x = ldfd(m, ea); r[a] = ea; return; }
        case 663: stfs(m, ea_x(), f[d].x); return;
        case 695: { const uint32_t ea = r[a] + r[b]; stfs(m, ea, f[d].x); r[a] = ea; return; }
        case 727: stfd(m, ea_x(), f[d].x); return;
        case 759: { const uint32_t ea = r[a] + r[b]; stfd(m, ea, f[d].x); r[a] = ea; return; }
        case 983: stfiwx(m, ea_x(), f[d].x); return;

        case 19: r[d] = mfcr(cr); return;
        case 144: mtcrf(cr, w >> 12 & 0xFF, r[d]); return;
        case 512:
            cr[d >> 2] = CRF{xer.so, xer.ov, xer.ca, 0};
            xer.so = xer.ov = xer.ca = 0;
            return;
        case 339: {
            const uint32_t n = b << 5 | a;
            r[d] = n == 1 ? xer_pack(xer) : n == 8 ? c.lr : n == 9 ? c.ctr : n == 22 ? fepor_mfdec() : c.spr[n];
            return;
        }
        case 467: {
            const uint32_t n = b << 5 | a, v = r[d];
            if (n == 1) xer = xer_unpack(v);
            else if (n == 8) c.lr = v;
            else if (n == 9) c.ctr = v;
            else if (n == 22) fepor_mtdec(v);
            else c.spr[n] = v;
            if (n == 923) fepor_lc_dma(&c);
            return;
        }
        case 371: r[d] = mftb(b << 5 | a); return;
        case 83: r[d] = c.msr; return;
        case 146: c.msr = r[d]; return;
        case 595: r[d] = c.sr[a & 15]; return;
        case 210: c.sr[a & 15] = r[d]; return;
        case 659: r[d] = c.sr[r[b] >> 28]; return;
        case 242: c.sr[r[b] >> 28] = r[d]; return;

        case 54:   // dcbst
        case 86:   // dcbf
        case 246:  // dcbtst
        case 278:  // dcbt
        case 306:  // tlbie
        case 470:  // dcbi
        case 566:  // tlbsync
        case 598:  // sync
        case 854:  // eieio
        case 982:  // icbi
            return;
        case 1014: dcbz(m, ea_x()); return;
        default: return bad();
    }
}

}  // namespace

void interpret(Context& c, uint32_t pc) {
    bool wait = true;  // decided by frame_pace() before every call that may wait
    for (;;) {
        if (pc == kPaceA || pc == kPaceB)
            wait = frame_pace(c.ram, c.r[13] + 0xffff9504u, ld32(c.ram, c.r[13] + 0xffff9500u), c.r[3]);
        const uint32_t w = ld32(c.ram, pc), op = w >> 26, next = pc + 4;
        const bool toLr = op == 19 && (w >> 1 & 0x3FF) == 16, toCtr = op == 19 && (w >> 1 & 0x3FF) == 528;
        if (op != 16 && op != 18 && !toLr && !toCtr) {
            if (op == 19 && (w >> 1 & 0x3FF) == 50) unimplemented(c, pc, w);  // rfi: only in interrupt handlers
            step(c, pc, w);
            pc = next;
            continue;
        }

        // A branch. Its target, before the link register changes.
        const uint32_t base = w & 2 ? 0 : pc;
        const uint32_t target = op == 18   ? base + (uint32_t)((int32_t)(w << 6) >> 6 & ~3)
                                : op == 16 ? base + (uint32_t)(int32_t)(int16_t)(w & 0xFFFC)
                                : toLr     ? c.lr & ~3u
                                           : c.ctr & ~3u;
        bool taken = true;
        if (op != 18) {
            const uint32_t bo = w >> 21 & 31, bi = w >> 16 & 31;
            if (!(bo & 4)) taken = (--c.ctr != 0) != ((bo & 2) != 0);
            if (!(bo & 16)) taken = taken && (crbit_get(c.cr, (int)bi) != 0) == ((bo & 8) != 0);
        }
        if (w & 1) c.lr = next;
        if (!taken || (w & 1 && target == next)) {
            pc = next;
            continue;
        }

        const uint32_t from = pc;
        HostFn function = abi_find_function(target);
        if (from == kWaitA || from == kWaitB) function = abi_find_function(wait ? kWaitForRetrace : kYield);
        if (!function) {  // inside a function
            if (target <= from && --fepor_ticks == 0) fepor_poll(&c);
            pc = target;
            continue;
        }
        // The function comes back to where the link register points now.
        const uint32_t back = c.lr & ~3u;
        function(c);
        pc = back;
        if (target == kLoadContext) {
            // The thread goes on where its context was saved, unless an interrupt handler
            // made it wait: then the interrupted code goes on (see fepor::Unwind).
            if (c.spr[kSprHleStatus] == 1) unwind();
            pc = c.lr & ~3u;
        }
    }
}

}  // namespace fepor::rt
