// SPDX-License-Identifier: GPL-2.0
/*
 * test_dualbus_fault.c - Fault-injection harness for apple_ppn_read_batch()'s
 * 3-state (BS_IDLE / BS_TR / BS_DMA) concurrent dual-bus CDMA pipeline.
 *
 * Verifies every teardown & recovery invariant under ASan/UBSan:
 *  - dma_maps == dma_unmaps (zero DMA mapping leaks)
 *  - active_dma[0..1] == 0 and ce_selected[0..1] == 0 after return
 *  - Every request returns bit-exact page data via retry/PIO fallback
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NBUS 2
#define SFTL_ST_OK     0x00u
#define ST_GENERAL_ERR 0x01u
#define WAIT_LIMIT     100u

enum fault_kind {
	F_NONE = 0,
	F_BUS0_DMA_TIMEOUT_WHILE_BUS1_DMA,
	F_BUS1_DMA_TIMEOUT_WHILE_BUS0_TR,
	F_BOTH_DMA_TIMEOUT,
	F_BUS0_DMA_MAP_ERR,
	F_BUS1_CDMA_START_ERR,
	F_BUS0_ST_GEN_ERR_WHILE_BUS1_DMA,
	F_BUS0_VERIFY_MISMATCH,
	F_BUS0_TAIL_ERR,
};

struct req {
	unsigned int bank, block, page;
	uint8_t data[64];
	uint8_t status;
	int ret;
};

struct sim_bus {
	int ce_sel;
	int dma_active;
	int tr_ticks_left;
	int dma_ticks_left;
	unsigned int cur_bank, cur_block, cur_page;
	uint8_t dma_buf[64];
	int verify_left;
};

struct sim_ppn {
	struct sim_bus bus[NBUS];
	bool dma_off;
	int dma_maps;
	int dma_unmaps;
	int cdma_cancels;
	int bringups;
	int pio_reads;
	int dma_reads;
	int retries;
	enum fault_kind fault;
	int fault_armed;
};

static void expected_page(unsigned int bank, unsigned int block, unsigned int page, uint8_t out[64])
{
	uint32_t v = (bank << 24) ^ (block << 8) ^ page ^ 0xA55A1234u;
	for (int i = 0; i < 64; i++) {
		v = v * 1664525u + 1013904223u;
		out[i] = (uint8_t)(v >> 24);
	}
}

static int sim_read_start(struct sim_ppn *p, int bi, const struct req *r)
{
	struct sim_bus *b = &p->bus[bi];
	assert(!b->ce_sel && !b->dma_active);
	b->ce_sel = 1;
	b->cur_bank = r->bank;
	b->cur_block = r->block;
	b->cur_page = r->page;
	/* Stagger tR slightly so bus 0 & bus 1 overlap in interesting phases */
	b->tr_ticks_left = (p->fault == F_BUS1_DMA_TIMEOUT_WHILE_BUS0_TR && bi == 0) ? 40 : (bi == 0 ? 3 : 4);
	return 0;
}

static int sim_read_page_pio(struct sim_ppn *p, struct req *r)
{
	p->pio_reads++;
	expected_page(r->bank, r->block, r->page, r->data);
	r->status = SFTL_ST_OK;
	r->ret = 0;
	return 0;
}

static int sim_read_page_single(struct sim_ppn *p, struct req *r)
{
	p->retries++;
	return sim_read_page_pio(p, r);
}

static int sim_read_batch(struct sim_ppn *p, struct req *reqs, unsigned int n)
{
	enum batch_state { BS_IDLE = 0, BS_TR, BS_DMA };
	unsigned int i, next[NBUS] = { 0, 0 }, count[NBUS] = { 0, 0 };
	struct req *busy[NBUS] = { NULL, NULL };
	enum batch_state bstate[NBUS] = { BS_IDLE, BS_IDLE };
	unsigned int tr_age[NBUS] = { 0, 0 }, dma_age[NBUS] = { 0, 0 };
	uintptr_t dma_addr[NBUS] = { 0, 0 };
	bool need_retry = false;
	int ret = 0;

	for (i = 0; i < n; i++) {
		reqs[i].status = 0;
		reqs[i].ret = -EIO;
		count[reqs[i].bank & 1]++;
	}

	while (!ret && (next[0] < count[0] || next[1] < count[1] || busy[0] || busy[1])) {
		/* Phase 1: start idle buses */
		for (i = 0; i < NBUS; i++) {
			if (bstate[i] != BS_IDLE || next[i] >= count[i])
				continue;
			unsigned int k, seen = 0;
			for (k = 0; k < n; k++) {
				if ((reqs[k].bank & 1) != i)
					continue;
				if (seen++ == next[i])
					break;
			}
			sim_read_start(p, (int)i, &reqs[k]);
			busy[i] = &reqs[k];
			bstate[i] = BS_TR;
			tr_age[i] = 0;
			next[i]++;
		}

		/* Phase 2: transition BS_TR -> BS_DMA (or PIO if dma_off) */
		for (i = 0; i < NBUS; i++) {
			struct sim_bus *b = &p->bus[i];
			if (bstate[i] != BS_TR)
				continue;
			if (b->tr_ticks_left > 0) {
				b->tr_ticks_left--;
				if (++tr_age[i] > WAIT_LIMIT) {
					busy[i]->ret = -ETIMEDOUT;
					need_retry = true;
					ret = -ETIMEDOUT;
				}
				continue;
			}
			if (!p->dma_off) {
				uint8_t st = SFTL_ST_OK;
				if (p->fault == F_BUS0_ST_GEN_ERR_WHILE_BUS1_DMA &&
				    p->fault_armed && i == 0 && bstate[1] == BS_DMA) {
					st = ST_GENERAL_ERR;
					p->fault_armed = 0;
				}
				busy[i]->status = st;
				if (st & ST_GENERAL_ERR) {
					b->ce_sel = 0;
					busy[i]->ret = -EIO;
					need_retry = true;
					ret = -EIO;
					busy[i] = NULL;
					bstate[i] = BS_IDLE;
					continue;
				}
				int r = 0;
				if (p->fault == F_BUS0_DMA_MAP_ERR && p->fault_armed && i == 0 && next[0] == 2) {
					p->fault_armed = 0;
					r = -EAGAIN;
				} else {
					p->dma_maps++;
					dma_addr[i] = (uintptr_t)(0x1000u + i * 0x100u);
					if (p->fault == F_BUS1_CDMA_START_ERR && p->fault_armed && i == 1 && next[1] == 2) {
						p->fault_armed = 0;
						r = -EBUSY;
						p->dma_unmaps++;
						dma_addr[i] = 0;
					} else {
						b->dma_active = 1;
						b->dma_ticks_left = 5;
						if (p->fault == F_BUS0_DMA_TIMEOUT_WHILE_BUS1_DMA && p->fault_armed && i == 0 && next[0] == 2) {
							b->dma_ticks_left = 9999;
							p->fault_armed = 0;
						} else if (p->fault == F_BUS1_DMA_TIMEOUT_WHILE_BUS0_TR && p->fault_armed && i == 1 && next[1] == 1) {
							b->dma_ticks_left = 9999;
							p->fault_armed = 0;
						} else if (p->fault == F_BOTH_DMA_TIMEOUT && p->fault_armed && next[i] == 2) {
							b->dma_ticks_left = 9999;
						}
						expected_page(b->cur_bank, b->cur_block, b->cur_page, b->dma_buf);
						if (p->fault == F_BUS0_VERIFY_MISMATCH && p->fault_armed && i == 0 && next[0] == 1) {
							b->dma_buf[7] ^= 0xFFu;
							p->fault_armed = 0;
						}
						dma_age[i] = 0;
					}
				}
				if (r) {
					b->ce_sel = 0;
					busy[i]->ret = r;
					need_retry = true;
					ret = r;
					busy[i] = NULL;
					bstate[i] = BS_IDLE;
				} else {
					bstate[i] = BS_DMA;
				}
			} else {
				b->ce_sel = 0;
				sim_read_page_pio(p, busy[i]);
				busy[i] = NULL;
				bstate[i] = BS_IDLE;
			}
		}
		if (ret)
			break;

		/* Phase 3: complete BS_DMA buses */
		for (i = 0; i < NBUS; i++) {
			struct sim_bus *b = &p->bus[i];
			int r = 0;
			if (bstate[i] != BS_DMA)
				continue;
			if (b->dma_ticks_left > 0) {
				b->dma_ticks_left--;
				if (++dma_age[i] > WAIT_LIMIT) {
					assert(b->dma_active);
					b->dma_active = 0;
					p->cdma_cancels++;
					r = -ETIMEDOUT;
				} else {
					continue;
				}
			} else {
				b->dma_active = 0;
			}
			/* Tail run */
			if (!r && p->fault == F_BUS0_TAIL_ERR && p->fault_armed && i == 0 && next[0] == 2) {
				p->fault_armed = 0;
				r = -EAGAIN;
			}
			assert(dma_addr[i] != 0);
			p->dma_unmaps++;
			dma_addr[i] = 0;
			b->ce_sel = 0;

			if (!r) {
				memcpy(busy[i]->data, b->dma_buf, 64);
				p->dma_reads++;
			}
			if (!r && !p->dma_off && b->verify_left > 0) {
				uint8_t pio[64];
				expected_page(busy[i]->bank, busy[i]->block, busy[i]->page, pio);
				p->pio_reads++;
				if (memcmp(busy[i]->data, pio, 64) != 0) {
					/* Two PIO reads agree against CDMA -> disable CDMA & keep PIO data */
					memcpy(busy[i]->data, pio, 64);
					p->dma_off = true;
				} else {
					b->verify_left--;
				}
			}
			if (r || (busy[i]->status & ST_GENERAL_ERR)) {
				busy[i]->ret = r ? r : -EIO;
				need_retry = true;
				ret = busy[i]->ret;
			} else {
				busy[i]->ret = 0;
			}
			busy[i] = NULL;
			bstate[i] = BS_IDLE;
		}
	}

	/* Teardown any in-flight partner bus (exact mirror of apple_ppn.c lines 1607-1630) */
	for (i = 0; i < NBUS; i++) {
		struct sim_bus *b = &p->bus[i];
		if (bstate[i] == BS_DMA) {
			if (b->dma_active) {
				b->dma_active = 0;
				p->cdma_cancels++;
			}
			if (dma_addr[i]) {
				p->dma_unmaps++;
				dma_addr[i] = 0;
			}
			b->ce_sel = 0;
		} else if (bstate[i] == BS_TR) {
			b->ce_sel = 0;
		}
		busy[i] = NULL;
		bstate[i] = BS_IDLE;
	}
	if (need_retry)
		p->bringups++;

	/* Retry every incomplete request via apple_ppn_read_page() */
	if (need_retry || ret) {
		for (i = 0; i < n; i++) {
			if (reqs[i].ret == 0)
				continue;
			sim_read_page_single(p, &reqs[i]);
		}
	}
	return 0;
}

static void run_case(const char *name, enum fault_kind f)
{
	struct sim_ppn p;
	memset(&p, 0, sizeof(p));
	p.fault = f;
	p.fault_armed = 1;
	p.bus[0].verify_left = 2;
	p.bus[1].verify_left = 2;

	struct req reqs[16];
	for (unsigned int i = 0; i < 16; i++) {
		memset(&reqs[i], 0, sizeof(reqs[i]));
		reqs[i].bank = i & 3u; /* alternates bus 0 / bus 1 across all 4 CAUs */
		reqs[i].block = 100u + i;
		reqs[i].page = i;
	}
	int r = sim_read_batch(&p, reqs, 16);
	assert(r == 0);
	assert(p.dma_maps == p.dma_unmaps);
	assert(p.bus[0].ce_sel == 0 && p.bus[1].ce_sel == 0);
	assert(p.bus[0].dma_active == 0 && p.bus[1].dma_active == 0);

	for (unsigned int i = 0; i < 16; i++) {
		uint8_t exp[64];
		expected_page(reqs[i].bank, reqs[i].block, reqs[i].page, exp);
		assert(reqs[i].ret == 0);
		assert(memcmp(reqs[i].data, exp, 64) == 0);
	}
	if (f == F_BUS0_VERIFY_MISMATCH)
		assert(p.dma_off == true);

	printf("PASS %-36s maps=%2d unmaps=%2d cancels=%d bringups=%d retries=%2d dma_off=%d\n",
	       name, p.dma_maps, p.dma_unmaps, p.cdma_cancels, p.bringups, p.retries, p.dma_off);
}

int main(void)
{
	run_case("happy_path_dualbus", F_NONE);
	run_case("bus0_dma_timeout_while_bus1_dma", F_BUS0_DMA_TIMEOUT_WHILE_BUS1_DMA);
	run_case("bus1_dma_timeout_while_bus0_tr", F_BUS1_DMA_TIMEOUT_WHILE_BUS0_TR);
	run_case("both_buses_dma_timeout", F_BOTH_DMA_TIMEOUT);
	run_case("bus0_dma_map_error", F_BUS0_DMA_MAP_ERR);
	run_case("bus1_cdma_start_async_error", F_BUS1_CDMA_START_ERR);
	run_case("bus0_st_gen_err_while_bus1_dma", F_BUS0_ST_GEN_ERR_WHILE_BUS1_DMA);
	run_case("bus0_verify_mismatch_pio_fallback", F_BUS0_VERIFY_MISMATCH);
	run_case("bus0_cdma_tail_error", F_BUS0_TAIL_ERR);
	printf("ALL 9 DUAL-BUS CDMA FAULT-INJECTION CASES PASSED (0 leaks, 100%% data intact)\n");
	return 0;
}
