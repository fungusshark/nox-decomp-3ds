#ifndef NOX_PLAYTEST_BUDGET_H
#define NOX_PLAYTEST_BUDGET_H

/*
 * Datagram byte budget for the playtest hook state packet (issue #48).
 *
 * The Old 3DS socket sysmodule Data Aborted (FAR 0x3, list-unlink helper)
 * while IP-fragmenting 1.8-3.5 KB hook datagrams at the default MTU 1400.
 * Every state packet must therefore fit in ONE IP packet:
 *   PT_MAX_DGRAM = 1400 (MTU) - 20 (IPv4 header) - 8 (UDP header) = 1372 B.
 *
 * Pure C (no engine/3DS deps) so scripts/test_playtest_gate.c can unit-test
 * the trim order on the host.
 *
 * Trim order (only when the untrimmed packet is over budget):
 *   1. events     -> newest first, down to PT_BUDGET_EV_RESERVE
 *   2. obelisks   -> down to PT_BUDGET_OBL_RESERVE
 *      scores     -> down to PT_BUDGET_SC_RESERVE (the caller writes the
 *                    local player's entry first, so it is the one kept)
 *   3. objects    -> drop from the end of the priority-sorted list
 *                    (pt_obj_sort_key: near missiles, players, monsters, ...
 *                    nearest first), so the nearest objects are kept
 *   4. reserves   -> with no objects left, trim events, obelisks, scores to 0
 *   5. still over -> the caller drops the packet (never sends a fragment)
 * Counts never exceed what the caller then writes, so section counts always
 * match the bytes on the wire.
 */

#include <stdbool.h>
#include <stdint.h>

#define PT_BUDGET_EV_RESERVE   8u  /* 160 B: >= 160 events/s at 20 Hz, host dedups by seq */
#define PT_BUDGET_SC_RESERVE   4u
#define PT_BUDGET_OBL_RESERVE  4u

typedef struct {
    uint32_t n_obj, n_ev, n_sc, n_ob; /* in: available, out: kept */
    uint32_t bytes;                   /* planned size (upper bound of the packet) */
    bool     obj_trimmed;             /* objects dropped for the budget */
    bool     tail_trimmed;            /* events / scores / obelisks dropped for the budget */
} pt_budget_t;

/* Lower *n (entries of sz bytes) toward floor lo just enough that *total
 * fits in budget, or down to lo. */
static inline void pt_budget_trim(uint32_t *n, uint32_t sz, uint32_t lo, uint32_t *total, uint32_t budget)
{
    if (lo > *n)
        lo = *n;
    if (*total <= budget || *n == lo)
        return;
    uint32_t k = (*total - budget + sz - 1u) / sz;
    if (k > *n - lo)
        k = *n - lo;
    *n -= k;
    *total -= k * sz;
}

/* base: bytes that are always sent (header, block headers, session, local
 * player name/ext). obj_cost[i]: upper bound of the bytes object i adds
 * (obj + ext + name if a player + missile entry if a missile). Returns false
 * when even base alone does not fit (the packet must be dropped). */
static inline bool pt_budget_plan(uint32_t budget, uint32_t base, const uint16_t *obj_cost,
                                  uint32_t ev_sz, uint32_t sc_sz, uint32_t ob_sz, pt_budget_t *p)
{
    const uint32_t ev0 = p->n_ev, sc0 = p->n_sc, ob0 = p->n_ob, obj0 = p->n_obj;
    uint32_t total = base + p->n_ev * ev_sz + p->n_sc * sc_sz + p->n_ob * ob_sz;
    for (uint32_t i = 0; i < p->n_obj; ++i)
        total += obj_cost[i];

    pt_budget_trim(&p->n_ev, ev_sz, PT_BUDGET_EV_RESERVE, &total, budget);
    pt_budget_trim(&p->n_ob, ob_sz, PT_BUDGET_OBL_RESERVE, &total, budget);
    pt_budget_trim(&p->n_sc, sc_sz, PT_BUDGET_SC_RESERVE, &total, budget);
    while (p->n_obj > 0 && total > budget)
        total -= obj_cost[--p->n_obj];
    pt_budget_trim(&p->n_ev, ev_sz, 0u, &total, budget);
    pt_budget_trim(&p->n_ob, ob_sz, 0u, &total, budget);
    pt_budget_trim(&p->n_sc, sc_sz, 0u, &total, budget);

    p->bytes = total;
    p->obj_trimmed = p->n_obj < obj0;
    p->tail_trimmed = p->n_ev < ev0 || p->n_sc < sc0 || p->n_ob < ob0;
    return total <= budget;
}

#endif
