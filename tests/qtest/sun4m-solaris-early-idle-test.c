/*
 * QTest: halting the CPU in the Solaris 2.1 and 2.2 idle loops on sun4m
 *
 * A boot PROM runs a loop laid out as the idle loop of one of these
 * kernels (see target/sparc/solaris_idle.c), with %i5 pointing to the CPU
 * structure in RAM:
 *
 * - 2.1: spins while the CPU's bit (CPU->cpu_id, 0) of dqactmap is clear,
 *   then leaves the loop.
 * - 2.2 as LEMU found it (Generic_101535-01): while ncpus is 1, calls
 *   "swtch" when the word disp_nrunnable is not 0.
 * - 2.2 Generic (the 2.2 CD's kernel): the same loop, but it calls swtch
 *   when the signed halfword disp_maxrunpri is not -1.
 *
 * The test sets the kernel variables in RAM before the CPU starts. With
 * nothing to do, interrupts enabled at level 0 and none pending, QEMU
 * halts the CPU at the loop's branch back to its top. The loop has no side
 * effect to count, so the test reads QEMU's trace: the layout's match
 * (sparc_solaris_early_idle_match) and the halts (sparc_solaris_idle). The
 * fake swtch and the code after the loop count their rounds in RAM. The
 * loop must not halt with solaris-idle=off, with work, at interrupt level
 * 15, with two CPUs, with ncpus not 1, or when a word differs from the
 * kernel's; it must halt when only the other halfword of the word holding
 * disp_maxrunpri changes, and when disp_maxrunpri is the word's second
 * halfword. With the CPU's counter-timer interrupting every millisecond
 * (level 14), each tick must wake the CPU, its handler must run and the
 * loop must halt again.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

/* RAM: the CPU structure, the kernel variables and the test's counters */
#define RAM_CPU         0x1000ULL               /* %i5; cpu_id at 0 */
#define RAM_SWTCH       (RAM_CPU + 0x80)
#define RAM_OUT         (RAM_CPU + 0x84)
#define RAM_TICKS       (RAM_CPU + 0x88)
#define RAM_TRAP        (RAM_CPU + 0x8c)
#define RAM_NCPUS       (RAM_CPU + 0x100)
#define RAM_DQACTMAP    (RAM_CPU + 0x104)
#define NRUNNABLE_OFF   0x58                    /* 2.2: disp_nrunnable */
#define MAXRUNPRI_OFF   0x38                    /* 2.2 Generic */
#define PROM_WORDS      0x400
#define CODE            0x100                   /* word index of the code */
#define TRAP_TICK       0x1e                    /* interrupt level 14 */
#define MAX_CODE        96

/* Word indexes in code[]: the set-up, then the layout's loop at TOP */
enum {
    TICK_SETUP = 2,             /* the counter-timer at SS-5's address */
    TOP = 15,
};

#define NOP             0x01000000
#define CALL(from, to)  (0x40000000 | (((to) - (from)) & 0x3fffffff))
#define BR(op, from, to) ((op) | (((to) - (from)) & 0x3fffff))
#define BA              0x10800000
#define BE_A            0x22800000
#define RETL            0x81c3e008
/* Put the word w at code[n]: w may use n (the address of the word) */
#define EMIT(w)         do { uint32_t w_ = (w); code[n] = w_; n++; } while (0)

typedef enum Layout {
    L21,                /* 2.1: dqactmap */
    L22,                /* 2.2 Generic_101535-01: disp_nrunnable */
    L22G,               /* 2.2 Generic: disp_maxrunpri */
} Layout;

typedef struct IdleCase {
    const char *name;
    const char *machine;
    Layout layout;
    uint32_t work;      /* dqactmap, disp_nrunnable or disp_maxrunpri */
    uint32_t ncpus;
    uint32_t psr;
    int off;            /* 2.2: the offset of the work word, if not the usual */
    uint32_t other;     /* 2.2 Generic: the word's other halfword */
    bool tick;          /* a counter-timer interrupt every millisecond */
    bool bad_word;      /* a word of the loop differs from the kernel's */
    bool halts;
    bool swtch;         /* swtch runs */
    bool out;           /* the loop is left */
} IdleCase;

static int work_off(const IdleCase *c)
{
    return c->off ? c->off : c->layout == L22 ? NRUNNABLE_OFF : MAXRUNPRI_OFF;
}

/*
 * The layout's loop from code[TOP] as the kernel has it, then the code
 * after the loop, swtch and the tick handler; the index after the last
 * word. *tick is the handler's.
 */
static int write_loop(const IdleCase *c, uint32_t *code, int *tick)
{
    int n = TOP - 1, top, idle, out, swtch, off = work_off(c);

    if (c->layout == L21) {
        /*
         *        sethi %hi(dqactmap), %o1
         * top:   ldub  [%i5], %o0          CPU->cpu_id
         *        ld    [%o1 + lo], %o1     dqactmap
         *        mov   1, %o2
         *        sll   %o2, %o0, %o2
         *        btst  %o1, %o2
         *        be,a  top                 <- the hook
         *         sethi %hi(dqactmap), %o1
         */
        top = TOP;
        out = top + 7;
        EMIT(0x13000004);                   /* sethi %hi(0x1000), %o1 */
        EMIT(0xd00f4000);                   /* ldub [%i5], %o0 */
        EMIT(0xd2026104);                   /* ld [%o1 + 0x104], %o1 */
        EMIT(c->bad_word ? 0x94102002 :     /* mov 2, %o2 */
                           0x94102001);     /* mov 1, %o2 */
        EMIT(0x952a8008);                   /* sll %o2, %o0, %o2 */
        EMIT(0x808a8009);                   /* btst %o1, %o2 */
        EMIT(BR(BE_A, n, top));
        EMIT(0x13000004);                   /* sethi %hi(0x1000), %o1 */
        swtch = out + 6;
    } else {
        /*
         *        ld(sh) [%i5 + off], %l1
         * top:   tst   %l1  |  cmp %l1, -1
         *        be,a  idle
         *         sethi %hi(ncpus), %l2
         *        call  swtch
         *         nop
         *        sethi %hi(ncpus), %l2
         * idle:  ld    [%l2 + lo], %l2
         *        cmp   %l2, 1
         *        be,a  top                 <- the hook
         *         ld(sh) [%i5 + off], %l1
         */
        uint32_t ld = (c->layout == L22 ? 0xe2076000 :  /* ld [%i5], %l1 */
                                          0xe2576000) | /* ldsh [%i5], %l1 */
                      off;

        top = TOP;
        idle = top + 6;
        out = top + 10;
        swtch = out + 6;
        EMIT(ld);
        EMIT(c->layout == L22 ? 0x80900011 :            /* tst %l1 */
                                0x80a47fff);            /* cmp %l1, -1 */
        EMIT(BR(BE_A, n, idle));
        EMIT(0x25000004);                   /* sethi %hi(0x1000), %l2 */
        EMIT(CALL(n, swtch));
        EMIT(NOP);
        EMIT(0x25000004);                   /* sethi %hi(0x1000), %l2 */
        g_assert_cmpint(n, ==, idle);
        EMIT(0xe404a100);                   /* ld [%l2 + 0x100], %l2 */
        EMIT(c->bad_word ? 0x80a4a002 :     /* cmp %l2, 2 */
                           0x80a4a001);     /* cmp %l2, 1 */
        EMIT(BR(BE_A, n, top));
        EMIT(ld);
    }

    /* After the loop: count the rounds here */
    g_assert_cmpint(n, ==, out);
    EMIT(0x07000004);                       /* sethi %hi(0x1000), %g3 */
    EMIT(0xc800e084);                       /* ld [%g3 + 0x84], %g4 */
    EMIT(0x88012001);                       /* inc %g4 */
    EMIT(0xc820e084);                       /* st %g4, [%g3 + 0x84] */
    EMIT(BR(BA, n, out));
    EMIT(NOP);

    /* swtch: count the calls */
    g_assert_cmpint(n, ==, swtch);
    EMIT(0x07000004);                       /* sethi %hi(0x1000), %g3 */
    EMIT(0xc800e080);                       /* ld [%g3 + 0x80], %g4 */
    EMIT(0x88012001);                       /* inc %g4 */
    EMIT(0xc820e080);                       /* st %g4, [%g3 + 0x80] */
    EMIT(RETL);
    EMIT(NOP);

    /* The tick: count it, read the limit to clear the interrupt, return */
    *tick = n;
    EMIT(0x27000004);                       /* sethi %hi(0x1000), %l3 */
    EMIT(0xe804e088);                       /* ld [%l3 + 0x88], %l4 */
    EMIT(0xa8052001);                       /* inc %l4 */
    EMIT(0xe824e088);                       /* st %l4, [%l3 + 0x88] */
    EMIT(0x2b1c7400);                       /* sethi %hi(0x71d00000), %l5 */
    EMIT(0xc0056000);                       /* ld [%l5], %g0 */
    EMIT(0x81c44000);                       /* jmp %l1 */
    EMIT(0x81cc8000);                       /*  rett %l2 */
    g_assert_cmpint(n, <=, MAX_CODE);
    return n;
}

/*
 * The PROM: a trap table whose entries store their trap type at RAM_TRAP
 * and stop, but for the tick, and at 0x400 the loop. It runs from reset:
 * MMU off, so instructions come from the PROM and data from RAM.
 */
static char *write_prom(const IdleCase *c)
{
    uint32_t code[MAX_CODE] = {
        0x3b000004,             /*        sethi %hi(0x1000), %i5   CPU */
        0x81902000,             /*        wr    %g0, 0, %wim */
        /* TICK_SETUP: the tick's 7 words, or nops */
        0x051c7840,             /*        sethi %hi(0x71e10000), %g2 */
        0x03200000,             /*        sethi %hi(0x80000000), %g1 */
        0xc220a008,             /*        st    %g1, [%g2 + 8]  enable */
        0x051c7400,             /*        sethi %hi(0x71d00000), %g2 */
        0x030003e8,             /*        sethi %hi(0xfa000), %g1 */
        0x82106200,             /*        or    %g1, 0x200, %g1  1 ms */
        0xc220a000,             /*        st    %g1, [%g2]  CPU 0 limit */
        0x81882000 | c->psr,    /*        wr    %g0, psr, %psr */
        NOP,
        NOP,
        NOP,
        NOP,
        /* TOP - 1: the layout's loop */
    };
    uint32_t be[PROM_WORDS] = { 0 };
    char *path = NULL;
    int fd, i, n, tick;

    n = write_loop(c, code, &tick);

    /* Reset (trap 0): b 0x400 */
    be[0] = cpu_to_be32(BA | CODE);
    be[1] = cpu_to_be32(NOP);
    for (i = 1; i < CODE / 4; i++) {
        be[4 * i] = cpu_to_be32(0x03000004);     /* sethi %hi(0x1000), %g1 */
        be[4 * i + 1] = cpu_to_be32(0x84102000 | i);    /* mov i, %g2 */
        be[4 * i + 2] = cpu_to_be32(0xc420608c); /* st %g2, [%g1 + 0x8c] */
        be[4 * i + 3] = cpu_to_be32(BA);         /* b . */
    }
    be[4 * TRAP_TICK] = cpu_to_be32(BR(BA, 4 * TRAP_TICK, CODE + tick));
    be[4 * TRAP_TICK + 1] = cpu_to_be32(NOP);
    for (i = 0; i < n; i++) {
        be[CODE + i] = cpu_to_be32(code[i]);
    }
    if (!c->tick) {
        for (i = TICK_SETUP; i < TICK_SETUP + 7; i++) {
            be[CODE + i] = cpu_to_be32(NOP);
        }
    }
    fd = g_file_open_tmp("sun4m-solaris-early-idle-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, be, sizeof(be)), ==, sizeof(be));
    close(fd);
    return path;
}

static int count(const char *text, const char *what)
{
    const char *p;
    int n = 0;

    for (p = text; (p = strstr(p, what)); p++) {
        n++;
    }
    return n;
}

static const char *const match[] = {
    [L21] = "Solaris 2.1 idle loop",
    [L22] = "Solaris 2.2 idle loop",
    [L22G] = "Solaris 2.2 Generic idle loop",
};

static void test_idle(const void *data)
{
    const IdleCase *c = data;
    g_autofree char *prom = write_prom(c);
    g_autofree char *log = NULL;
    g_autofree char *trace = NULL;
    QTestState *qts;
    uint32_t swtch, out, ticks;
    int fd, off = work_off(c), halts;

    fd = g_file_open_tmp("sun4m-solaris-early-idle-trace-XXXXXX", &log, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    qts = qtest_initf("-machine %s -accel tcg -bios %s -S "
                      "-trace sparc_solaris_idle "
                      "-trace sparc_solaris_early_idle_match -D %s",
                      c->machine, prom, log);

    /* The kernel's variables, before the CPU starts */
    qtest_writel(qts, RAM_NCPUS, c->ncpus);
    if (c->layout == L21) {
        qtest_writel(qts, RAM_DQACTMAP, c->work);
    } else if (c->layout == L22) {
        qtest_writel(qts, RAM_CPU + off, c->work);
    } else {
        qtest_writew(qts, RAM_CPU + off, c->work);
        qtest_writew(qts, RAM_CPU + (off ^ 2), c->other);
    }
    qtest_qmp_assert_success(qts, "{ 'execute': 'cont' }");

    g_usleep(600 * 1000);
    swtch = qtest_readl(qts, RAM_SWTCH);
    out = qtest_readl(qts, RAM_OUT);
    ticks = qtest_readl(qts, RAM_TICKS);
    g_assert_cmphex(qtest_readl(qts, RAM_TRAP), ==, 0);
    qtest_quit(qts);
    unlink(prom);

    g_assert_true(g_file_get_contents(log, &trace, NULL, NULL));
    unlink(log);
    halts = count(trace, "idle loop halt");
    g_test_message("%s: %d halts, %" PRIu32 " swtch, %" PRIu32 " out, "
                   "%" PRIu32 " ticks in 600 ms", c->machine, halts, swtch,
                   out, ticks);

    if (c->halts) {
        g_assert_cmpint(count(trace, match[c->layout]), >, 0);
        g_assert_cmpint(halts, >, 0);
    } else {
        g_assert_cmpint(halts, ==, 0);
    }
    if (c->tick) {
        /* each tick wakes the CPU, the loop halts again after 100 us */
        g_assert_cmpuint(ticks, >, 50);
        g_assert_cmpint(halts, >, 50);
    }
    if (c->swtch) {
        g_assert_cmpuint(swtch, >, 0);
    } else {
        g_assert_cmpuint(swtch, ==, 0);
    }
    if (c->out) {
        g_assert_cmpuint(out, >, 0);
    } else {
        g_assert_cmpuint(out, ==, 0);
    }
}

#define PSR_S_ET        0xa0
#define PSR_S_ET_PIL15  0xfa0

int main(int argc, char **argv)
{
    static const IdleCase cases[] = {
        /* 2.1: dqactmap */
        { "2.1/idle", "SS-5", L21, .psr = PSR_S_ET, .halts = true },
        { "2.1/idle-ss20", "SS-20", L21, .psr = PSR_S_ET, .halts = true },
        /* another CPU's bit: still nothing for this one */
        { "2.1/other-cpu", "SS-5", L21, .work = 2, .psr = PSR_S_ET,
          .halts = true },
        { "2.1/work", "SS-5", L21, .work = 1, .psr = PSR_S_ET, .out = true },
        { "2.1/off", "SS-5,solaris-idle=off", L21, .psr = PSR_S_ET },
        { "2.1/pil15", "SS-5", L21, .psr = PSR_S_ET_PIL15 },
        { "2.1/smp2", "SS-20 -smp 2", L21, .psr = PSR_S_ET },
        { "2.1/other-word", "SS-5", L21, .psr = PSR_S_ET, .bad_word = true },
        { "2.1/tick", "SS-5", L21, .psr = PSR_S_ET, .tick = true,
          .halts = true },
        /* 2.2 Generic_101535-01: disp_nrunnable */
        { "2.2/idle", "SS-5", L22, .ncpus = 1, .psr = PSR_S_ET,
          .halts = true },
        { "2.2/runnable", "SS-5", L22, .work = 1, .ncpus = 1,
          .psr = PSR_S_ET, .swtch = true },
        { "2.2/ncpus2", "SS-5", L22, .ncpus = 2, .psr = PSR_S_ET,
          .out = true },
        { "2.2/off", "SS-5,solaris-idle=off", L22, .ncpus = 1,
          .psr = PSR_S_ET },
        /* 2.2 Generic: disp_maxrunpri */
        { "2.2-generic/idle", "SS-5", L22G, .work = 0xffff, .ncpus = 1,
          .psr = PSR_S_ET, .halts = true },
        { "2.2-generic/idle-ss10", "SS-10", L22G, .work = 0xffff, .ncpus = 1,
          .psr = PSR_S_ET, .halts = true },
        /* disp_max_unbound_pri, the word's other halfword, doesn't count */
        { "2.2-generic/other-half", "SS-5", L22G, .work = 0xffff,
          .other = 0x3b, .ncpus = 1, .psr = PSR_S_ET, .halts = true },
        /* disp_maxrunpri as the word's second halfword */
        { "2.2-generic/second-half", "SS-5", L22G, .work = 0xffff,
          .other = 0x3b, .off = 0x3a, .ncpus = 1, .psr = PSR_S_ET,
          .halts = true },
        /* priority 0 is queued: work, where the other 2.2 would halt */
        { "2.2-generic/pri0", "SS-5", L22G, .work = 0, .ncpus = 1,
          .psr = PSR_S_ET, .swtch = true },
        { "2.2-generic/pri59", "SS-5", L22G, .work = 59, .ncpus = 1,
          .psr = PSR_S_ET, .swtch = true },
        { "2.2-generic/second-half-pri0", "SS-5", L22G, .work = 0,
          .other = 0xffff, .off = 0x3a, .ncpus = 1, .psr = PSR_S_ET,
          .swtch = true },
        { "2.2-generic/ncpus2", "SS-5", L22G, .work = 0xffff, .ncpus = 2,
          .psr = PSR_S_ET, .out = true },
        { "2.2-generic/off", "SS-5,solaris-idle=off", L22G, .work = 0xffff,
          .ncpus = 1, .psr = PSR_S_ET },
        { "2.2-generic/pil15", "SS-5", L22G, .work = 0xffff, .ncpus = 1,
          .psr = PSR_S_ET_PIL15 },
        { "2.2-generic/smp2", "SS-20 -smp 2", L22G, .work = 0xffff,
          .ncpus = 1, .psr = PSR_S_ET },
        /* cmp %l2, 2: not the kernel's loop, and it is left */
        { "2.2-generic/other-word", "SS-5", L22G, .work = 0xffff, .ncpus = 1,
          .psr = PSR_S_ET, .bad_word = true, .out = true },
        { "2.2-generic/tick", "SS-5", L22G, .work = 0xffff, .ncpus = 1,
          .psr = PSR_S_ET, .tick = true, .halts = true },
    };
    int i;

    g_test_init(&argc, &argv, NULL);

#ifdef CONFIG_TRACE_LOG
    /* Every case reads the trace */
    if (qtest_has_accel("tcg")) {
        for (i = 0; i < ARRAY_SIZE(cases); i++) {
            g_autofree char *name =
                g_strdup_printf("sun4m-solaris-early-idle/%s", cases[i].name);

            qtest_add_data_func(name, &cases[i], test_idle);
        }
    }
#endif

    return g_test_run();
}
