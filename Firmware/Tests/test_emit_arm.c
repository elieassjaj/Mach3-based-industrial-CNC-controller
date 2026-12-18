/**
 * @file    test_emit_arm.c
 * @brief   Bit-exact equivalence of the two stepgen_core.c emission loops,
 *          run on a Cortex-M4 model (`make test-arm`).
 *
 * stepgen_core.c has two implementations of emit_run()'s hot loop: the
 * portable C reference, and (on ARMv7E-M) a single inline-asm block. This
 * program is linked against BOTH builds of the real stepgen_core.c at once:
 *
 *   stepgen_core_*      the build under test (asm path active)
 *   ref_stepgen_core_*  the same source built with -DSTEPGEN_NO_ASM, its
 *                       global symbols renamed by `objcopy --redefine-syms`
 *
 * and drives them through identical segment streams: every half-refill must
 * leave the DMA ring, every axis accumulator, the step counters and the
 * fault word identical. It exercises the real engine (segment boundaries,
 * DIR guard, closed-form step count), not a re-implementation of the loop,
 * so it covers odd and even run lengths and every ring size.
 *
 * It only means anything on a Cortex-M4 (the asm path does not exist
 * elsewhere), so the Makefile runs it under qemu-arm -cpu cortex-m4. Exit
 * status 0 and the line "mismatches=0" mean equivalent.
 */
#include <stdio.h>
#include <string.h>

#include "stepgen_core.h"
#include "motion_segment_queue.h"

void ref_stepgen_core_init(stepgen_core_t *, const stepgen_axis_config_t *,
                           motion_segment_queue_t *, uint32_t *, uint32_t);
void ref_stepgen_core_rewind(stepgen_core_t *);
void ref_stepgen_core_fill_half(stepgen_core_t *, uint32_t, uint32_t);
void ref_stepgen_core_commit_half(stepgen_core_t *, uint32_t);
bool ref_stepgen_core_take_dir_write(stepgen_core_t *, uint32_t, uint32_t *);

#define MAX_RING 2048u

static uint64_t g_rng = 0x1234567887654321ull;

static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 16);
}

static const stepgen_axis_config_t k_cfg[MOTION_AXIS_COUNT] = {
    { 1u << 8,  1u << 8,  false },
    { 1u << 9,  1u << 9,  false },
    { 1u << 10, 1u << 10, false },
    { 1u << 11, 1u << 11, false },
    { 1u << 12, 1u << 12, true  },
};

static uint32_t buf_a[MAX_RING], buf_r[MAX_RING];
static motion_segment_queue_t q_a, q_r;
static stepgen_core_t core_a, core_r;

/* Magnitudes that stress the accumulator: zero, one, just below / at / above
 * the half-scale clamp, and uniform random. Sign is random. */
static int64_t pick_rate(void)
{
    int64_t m;
    switch (rnd() % 8u) {
    case 0:  m = 0;                 break;
    case 1:  m = 0x80000000LL;      break;      /* the clamp: carry every 2nd tick */
    case 2:  m = 0x7FFFFFFFLL;      break;
    case 3:  m = 1;                 break;
    case 4:  m = 0x40000000LL;      break;
    case 5:  m = 0x7FFFFFFFLL - (int64_t)(rnd() & 0xFu); break;
    default: m = (int64_t)(rnd() & 0x7FFFFFFFu); break;
    }
    return (rnd() & 1u) ? -m : m;
}

static uint32_t pick_phase(void)
{
    static const uint32_t special[] = {
        0u, 1u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 0xFFFFFFF0u
    };
    return (rnd() & 1u) ? special[rnd() % 6u] : rnd();
}

static unsigned long g_fills, g_bad;

static bool same(uint32_t ring)
{
    return memcmp(buf_a, buf_r, ring * sizeof(uint32_t)) == 0
        && memcmp(core_a.axis, core_r.axis, sizeof(core_a.axis)) == 0
        && core_a.faults == core_r.faults;
}

static void run_ring(uint32_t ring, unsigned iterations, bool corner_phase)
{
    memset(&q_a, 0, sizeof(q_a));
    memset(&q_r, 0, sizeof(q_r));
    msq_init(&q_a);
    msq_init(&q_r);
    memset(buf_a, 0, sizeof(buf_a));
    memset(buf_r, 0, sizeof(buf_r));
    stepgen_core_init(&core_a, k_cfg, &q_a, buf_a, ring);
    ref_stepgen_core_init(&core_r, k_cfg, &q_r, buf_r, ring);
    stepgen_core_rewind(&core_a);
    ref_stepgen_core_rewind(&core_r);

    if (corner_phase) {
        for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
            const uint32_t ph = pick_phase();
            core_a.axis[a].phase = ph;
            core_r.axis[a].phase = ph;
        }
    }

    uint32_t logical = 0;
    for (unsigned it = 0; it < iterations; it++) {
        while (msq_free(&q_a) > 2u) {
            motion_segment_t sg;
            memset(&sg, 0, sizeof(sg));
            switch (rnd() % 5u) {
            case 0:  sg.duration_ticks = 1u + rnd() % 7u;          break; /* short, odd */
            case 1:  sg.duration_ticks = ring / 2u;                break; /* one half   */
            case 2:  sg.duration_ticks = ring / 2u + 1u;           break;
            case 3:  sg.duration_ticks = 1u;                       break;
            default: sg.duration_ticks = 1u + rnd() % (ring * 2u); break;
            }
            for (uint32_t a = 0; a < MOTION_AXIS_COUNT; a++) {
                sg.rate[a] = pick_rate();
            }
            sg.seq = it;
            (void)msq_push(&q_a, &sg);
            (void)msq_push(&q_r, &sg);
        }

        const uint32_t ph = logical & 1u;
        uint32_t w_a = 0, w_r = 0;
        const bool d_a = stepgen_core_take_dir_write(&core_a, logical, &w_a);
        const bool d_r = ref_stepgen_core_take_dir_write(&core_r, logical, &w_r);
        stepgen_core_commit_half(&core_a, ph);
        ref_stepgen_core_commit_half(&core_r, ph);
        stepgen_core_fill_half(&core_a, ph, logical + 2u);
        ref_stepgen_core_fill_half(&core_r, ph, logical + 2u);
        logical++;
        g_fills++;

        if (d_a != d_r || w_a != w_r || !same(ring)) {
            g_bad++;
            if (g_bad < 5u) {
                printf("MISMATCH ring=%u iteration=%u\n", (unsigned)ring, it);
            }
            return;
        }
    }
}

int main(void)
{
    static const uint32_t rings[] = { 2u, 4u, 8u, 64u, 1024u, 2048u };

    printf("emit_run equivalence: asm path vs C reference, Cortex-M4\n");
    for (unsigned r = 0; r < sizeof(rings) / sizeof(rings[0]); r++) {
        run_ring(rings[r], 3000u, false);
        run_ring(rings[r], 3000u, true);
    }
    printf("fills=%lu mismatches=%lu\n", g_fills, g_bad);
    printf("%s\n", g_bad == 0u ? "PASS" : "FAIL");
    return g_bad == 0u ? 0 : 1;
}
