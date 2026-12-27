/*
 * C674x DSP core: instruction decoder, executor and pipeline timing.
 *
 * Written for the TH-D74 emulator so the radio's own DSP program (OMAP-L138
 * C674x, TI SYS/BIOS) can run next to QEMU's ARM. Plain C with no QEMU
 * dependencies: the same file builds into QEMU (thd74_dsp.c) and into the
 * standalone runner (emu/c6x/c6xrun.c).
 *
 * Model (TI SPRUFE8B, TMS320C674x CPU and Instruction Set Reference):
 *   - one execute packet issues per cycle; each instruction's result becomes
 *     visible after its delay slots (pending-write queue), branches take effect
 *     after five delay slots, multi-cycle NOPs and BNOP/CALLP count cycles;
 *   - header-based fetch packets with 16-bit compact instructions, expanded to
 *     their 32-bit equivalents;
 *   - SPLOOP loop buffer, interrupts (IER/IFR/ISTP, NMI), exceptions as a stop;
 *   - memory accesses happen at issue in program order; memory stalls are not
 *     modelled, so cycle counts are a lower bound.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef C674X_H
#define C674X_H

#include <stdint.h>
#include <stdbool.h>

/* control registers, numbered as MVC encodes them */
enum {
    CR_AMR = 0, CR_CSR, CR_IFR, CR_ICR, CR_IER, CR_ISTP, CR_IRP, CR_NRP,
    CR_DESR, CR_DETR, CR_TSCL, CR_TSCH, CR_ARP, CR_ILC, CR_RILC, CR_REP,
    CR_PCE1, CR_DNUM, CR_FADCR, CR_FAUCR, CR_FMCR, CR_SSR, CR_GPLYA, CR_GPLYB,
    CR_GFPGFR, CR_DIER, CR_TSR, CR_ITSR, CR_NTSR, CR_EFR, CR_EM, CR_IERR,
    CR_COUNT
};

/* units */
enum { U_L, U_S, U_M, U_D, U_N };

/* operand kinds of table-decoded forms (assembly order) */
enum { K_R1 = 1, K_R2, K_RD, K_P1, K_P2, K_PD, K_C1S, K_C1U, K_C2S, K_C2U, K_X };

#define X(m) MN_##m,
enum {
    MN_INVALID,
#include "c674x_mn.h"
    MN_COUNT
};
#undef X

typedef struct C6xForm {
    uint16_t mn;
    uint8_t unit;
    uint8_t nops;
    uint8_t k[4];
    uint8_t xs1;            /* cross path is on src1 (src2 is a long pair, or SUB op 0x17) */
} C6xForm;

/* one decoded instruction */
struct C674x;
typedef struct C6xInsn {
    uint32_t addr;          /* address of the instruction */
    uint32_t word;          /* 32-bit opcode (compact: the expanded opcode) */
    uint16_t mn;            /* MN_* */
    uint16_t form;          /* index into c6x_forms, 0 for hand-decoded */
    uint8_t unit, side;     /* U_*, 0 = .x1 / 1 = .x2 */
    uint8_t x;              /* cross path on src2 (shown as X) */
    uint8_t s1side, s2side, dside; /* register file of src1, src2 (or base), dst */
    uint8_t creg, z;        /* condition: creg 0 = always */
    uint8_t dst, src1, src2;/* register fields (0-31) */
    uint8_t p;              /* parallel with the next instruction */
    uint8_t compact;        /* came from a 16-bit opcode */
    uint8_t prot;           /* protected load (header PROT) */
    uint8_t len;            /* 2 or 4 */
    uint8_t st;             /* store (runs after the packet's other instructions) */
    /* loads/stores */
    uint8_t mode;           /* SPRUFE8B table C-3 mode field */
    uint8_t msize;          /* 1, 2, 4, 8 */
    uint8_t msign;          /* sign-extend loaded value */
    uint8_t ld;             /* 1 load, 0 store */
    uint8_t aligned;        /* 0 for LDNW/LDNDW/STNW/STNDW */
    uint8_t scaled;         /* offset scaled by size */
    uint8_t tside;          /* data register side (T1/T2) */
    int32_t cst;            /* constant operand */
    int32_t disp;           /* branch byte displacement */
    uint8_t n;              /* NOP count for NOP/BNOP, fields for others */
    uint8_t csta, cstb;     /* field-op constants */
    /*
     * fast path for table forms with 32-bit operands and result (set at
     * decode): source a, b and the result as register numbers (0-63), or
     * 0xff with the constant in fca / fcb
     */
    uint8_t fast, fa, fb, fd;
    uint8_t xk;             /* run_plain() dispatch: XK_* (set at decode) */
    int8_t ccr;             /* condition register (0-63), -1 always, -2 never */
    uint8_t umask;          /* SPMASK bit of the unit (0: none) */
    uint8_t msh, amask;     /* load/store: offset shift, address bits cleared */
    int32_t fca, fcb;
    /* the instruction's handler (exec_one), chosen from xk, mnemonic,
     * operand kinds and condition at decode and by epc_direct() */
#ifndef NO_FN
    int (*fn)(struct C674x *, const struct C6xInsn *, uint32_t next_pc);
    uint16_t fop;           /* the same as an index (FN_SWITCH builds) */
#endif
} C6xInsn;

/*
 * An execute packet run_plain() can issue without step(): up to
 * C6X_EPC_MAX instructions, copied from the decode cache in issue order
 * (stores last) and the address after it.
 */
#define C6X_EPC_MAX 8
#ifndef C6X_EPC_BITS
#define C6X_EPC_BITS 17
#endif
#define C6X_EPC_SIZE (1u << C6X_EPC_BITS)
typedef struct C6xEPC {
    uint32_t pc;
    uint32_t next;
    /* the packet that ran after this one last time (block chaining):
     * valid while succ_gen is the arena's generation */
    uint32_t succ_pc, succ_off, succ_gen;
    uint8_t k;
    C6xInsn in[];           /* k of them */
} C6xEPC;
/*
 * The packets sit one after another in an arena, in the order they were
 * first run (code that runs together lies together: a few hundred KB for the
 * hot set instead of a 9 MB table of fixed slots); a small hash table maps
 * pc -> record. A full arena starts over.
 */
typedef struct C6xEPSlot {
    uint32_t pc;            /* 1 = empty */
    uint32_t off;           /* record offset in the arena */
} C6xEPSlot;
#define C6X_EPA_SIZE (4u << 20)

typedef struct C6xMem {
    void *opaque;
    /* direct-mapped RAM ranges for speed; anything else goes to read/write */
    struct { uint32_t base, size; uint8_t *host; } ram[8];
    int nram;
    int last;               /* range of the last hit, tried first */
    uint32_t (*read)(void *opaque, uint32_t addr, int size);
    void (*write)(void *opaque, uint32_t addr, uint32_t val, int size);
} C6xMem;

#define C6X_EP_MAX 16

/*
 * Pending register writes, a timing wheel by the cycle they become visible
 * (slot due % C6X_PW): commit() drains the slots of the cycles that passed
 * instead of scanning and compacting one list every cycle. Every pending
 * write is due within C6X_PW cycles of pend_done (the longest delay is 9).
 * seq keeps the issue order where one commit covers several cycles.
 */
#define C6X_PW 32
#define C6X_PWCAP 64
typedef struct C6xPend {
    uint32_t val;
    uint16_t reg;           /* 0-63 register, 64+n control register n */
    uint32_t seq;
} C6xPend;

typedef struct C6xLoopInsn {
    C6xInsn insn;
    int16_t lc;             /* loading counter: cycle within the first iteration */
} C6xLoopInsn;

#define C6X_LOOPBUF 112     /* 14 execute packets x 8 instructions */
#define C6X_MAXII 14        /* largest SPLOOP initiation interval */

typedef struct C674x {
    uint32_t r[64];         /* A0-A31, B0-B31 */
    uint32_t cr[CR_COUNT];
    uint32_t pc;            /* address of the next execute packet */
    uint64_t cycle;
    C6xPend pw[C6X_PW][C6X_PWCAP];
    uint16_t pwn[C6X_PW];   /* writes in each slot */
    uint64_t pend_done;     /* every write due up to this cycle is committed */
    uint32_t pend_seq;
    int npend;              /* writes pending in all slots */
    C6xPend pwall[C6X_PW * C6X_PWCAP]; /* commit_merge()'s scratch */
    struct { uint64_t due; uint32_t to; } br[8];   /* taken branches in flight */
    int nbr;
    int nop_left;           /* multi-cycle NOP cycles still to run */
    uint32_t int_lines;     /* unused (interrupts are edges into IFR) */
    bool idle;              /* IDLE until an enabled interrupt */
    bool halted;            /* exception or invalid opcode: stopped */
    char halt_reason[96];
    uint64_t tsc_base;      /* TSCL/TSCH: cycle when TSCL was written */
    uint32_t tsch_latch;
    C6xMem mem;

    /* SPLOOP buffer */
    struct {
        bool active;        /* loop buffer in use */
        bool fresh;         /* SPLOOP issued this cycle (body starts next cycle) */
        bool loading;       /* first iteration still being fetched (before SPKERNEL) */
        bool fetch;         /* program memory fetch enabled */
        bool terminated;    /* no more iterations start */
        bool zero;          /* SPLOOP with ILC = 0: body runs as NOPs */
        int kind;           /* 0 SPLOOP, 1 SPLOOPD, 2 SPLOOPW */
        int ii, creg, z;    /* SPLOOPW condition */
        int k;              /* loop cycle (0 = first body cycle) */
        int kr;             /* k % ii */
        int dynlen;         /* body length, known at SPKERNEL */
        int started;        /* iterations started (including the first) */
        int term_k;         /* loop cycle where draining began */
        int delay;          /* SPKERNEL fetch delay (fstg * ii + fcyc) */
        uint8_t cond[4];    /* SPLOOPW / conditional SPLOOP(D) condition by loop cycle (k & 3) */
        /* reload (nested loops): the current invocation starts at loop cycle
         * base; a reloaded one runs iteration 0 from the buffer too, and the
         * invocation before it may still be draining (old) */
        int base;
        bool reloaded;      /* current invocation came from a reload */
        bool kernelr;       /* body ended with SPKERNELR (reload at the epilog's start) */
        bool reload_ok;     /* reload condition true, reload not started yet */
        bool reload_go;     /* SPMASKR issued: reload starts next cycle */
        struct { bool on; int base, started, first, end; } old;
        int ninsn;
        struct C6xLRec *lrec;   /* run_loading(): this invocation's loading cycles so far came from it */
        uint16_t kvalid;    /* run_kernel(): stages whose issue list is built */
        C6xLoopInsn buf[C6X_LOOPBUF];
        /* buffer entries by loading cycle mod ii, the cycles they issue on */
        uint8_t nslot[C6X_MAXII];
        uint8_t slot[C6X_MAXII][C6X_LOOPBUF];
        /* run_kernel(): per stage, the buffer entries in issue order (stores
         * last) and the lowest / highest loading cycle among them */
        uint8_t kn[C6X_MAXII];
        int16_t kminlc[C6X_MAXII], kmaxlc[C6X_MAXII];
        uint8_t kidx[C6X_MAXII][C6X_LOOPBUF];
        /* the loading record whose buffer contents buf[] holds (kept across invocations) */
        const struct C6xLRec *btag;
    } sp;

    /* double-precision ops that read operand high halves after E1 */
    struct { uint64_t when, issue; C6xInsn insn; uint32_t lo[3]; } dfr[8];
    int ndfr;

    /* breakpoints: c674x_run stops before issuing a packet at one of these */
    uint32_t bp[4];
    int nbp;
    bool bp_hit, bp_skip;

    /* statistics */
    uint64_t insns, packets, nop_cycles, idle_cycles, ints_taken;

    /* decode cache: fetch packet address -> decoded instructions */
    struct C6xFP *fpcache;
    uint32_t fpcache_mask;
    /* run_plain()'s execute packets: pc -> copies of their instructions */
    C6xEPSlot *eptab;
    uint8_t *eparena;
    uint32_t epa_used, epa_resets;
    uint32_t epa_gen;       /* counts every start-over of the arena (chaining) */
    /* SPLOOP loading records (run_loading): loop body pc -> the first
     * iteration's cycles as step() ran them; one being recorded */
    struct C6xLRec **lrtab;
    struct C6xLRec *lrcur;
    /* RAM pages of 64 KB wholly inside one mem.ram range: host - base, 0 if not */
    uintptr_t *pg;

    /* data watch: watch() is called for loads and stores in [watch_lo, watch_hi) */
    uint32_t watch_lo, watch_hi;
    void (*watch)(struct C674x *, uint32_t addr, int size, bool ld);

    /* optional L1 cache-miss counting (statistics only: no stall cycles) */
    struct C6xCacheSim *cache;

    /*
     * step()'s execute packet: here, not on its stack, since QEMU builds with
     * -ftrivial-auto-var-init=zero and would clear 1 KiB every cycle
     */
    const C6xInsn *ep[C6X_EP_MAX + C6X_LOOPBUF];

    /* hooks */
    void (*trace)(struct C674x *, const C6xInsn *const *ep, int n);
    void *hook_opaque;
} C674x;

/*
 * L1 caches as the C674x megamodule has them (SPRUFK5): L1P 32 KiB direct
 * mapped, 32-byte lines; L1D 32 KiB 2-way LRU, 64-byte lines, read-allocate.
 * Misses are counted by what backs the address (region[addr >> 24]):
 */
enum { C6X_MEM_L2, C6X_MEM_EXT_CACHED, C6X_MEM_EXT_UNCACHED, C6X_MEM_IO, C6X_MEM_KINDS };
typedef struct C6xCacheSim {
    uint8_t region[256];
    uint32_t l1p_tag[1024];             /* line address + 1, 0 = empty */
    uint32_t l1d_tag[256][2];
    uint8_t l1d_lru[256];               /* way to replace next */
    uint32_t last_fp;
    uint64_t fetch[C6X_MEM_KINDS];      /* fetch packets fetched from memory */
    uint64_t fetch_miss[C6X_MEM_KINDS]; /* L1P misses (uncached: every fetch) */
    uint64_t rd[C6X_MEM_KINDS], rd_miss[C6X_MEM_KINDS];
    uint64_t wr[C6X_MEM_KINDS], wr_miss[C6X_MEM_KINDS];
} C6xCacheSim;

void c674x_init(C674x *c, const C6xMem *mem);
void c674x_reset(C674x *c, uint32_t pc);
void c674x_flush_decode(C674x *c);
/* run until `cycles` more cycles have passed (or halted); returns cycles run */
uint64_t c674x_run(C674x *c, uint64_t cycles);
/* signal CPU interrupt n (4-15) or the NMI (n = 1): sets its IFR bit */
void c674x_set_irq(C674x *c, int n, int level);
void c674x_free(C674x *c);

/* decoding and disassembly (also used by the tests) */
int c674x_decode_fp(C674x *c, uint32_t fp, C6xInsn *out, int max);
void c674x_disasm(const C6xInsn *in, char *buf, int len);
const char *c674x_mn_name(int mn);

uint32_t c674x_rd(C674x *c, uint32_t addr, int size);
void c674x_wr(C674x *c, uint32_t addr, uint32_t val, int size);

#endif
