/*
 * Copyright 2026 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * SSP port synchronization. A port of the group defers SSE/SFRMEN and
 * TXEN/RXEN until all ports of the group reach the same step, the last one
 * applies the change to all ports at once with CMDSYNC/SYNCGO.
 *
 * The group is defined by the SSP_DMA_SYNC_DATA TLV:
 * - It stays defined until another TLV replaces it, count 0 dissolves it.
 *   Neither is possible while a port of the group is in use.
 * - It cannot list a port that is configured already.
 * - SSP0 is its clock reference: while the group is in use, SSP0 must not
 *   be used with another link clock source, even if it is not in the group.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(dai_intel_ssp);

#include "ssp.h"
#include "ssp_sync.h"

/* HW needs 3 BCLK periods to propagate CMDSYNC, 24 us at the slowest BCLK (8 kHz x 16 bit) */
#define SSP_SYNC_CMDSYNC_DELAY_US	24
#define SSP_SYNC_TIMEOUT_MARGIN_US	1000

BUILD_ASSERT(DAI_INTEL_SSP_NUM_INST <= 8, "port masks and I2SLSYNC.CMDSYNC have 8 bits");

enum ssp_sync_op {
	SSP_SYNC_SSE,
	SSP_SYNC_SFRMEN,
	SSP_SYNC_TXEN,
	SSP_SYNC_RXEN,
};

/** \brief Synchronization group requested by SSP_DMA_SYNC_DATA. */
struct ssp_sync_desc {
	/** global frame rate in Hz */
	uint32_t denominator;
	/** frame rate of each port */
	uint32_t rate[DAI_INTEL_SSP_NUM_INST];
	/** port mask per direction, indexed by DAI_DIR_PLAYBACK and DAI_DIR_CAPTURE */
	uint8_t members[2];
	/** synchronized FIFO per direction and port */
	uint8_t fifo[2][DAI_INTEL_SSP_NUM_INST];
};

/** \brief Synchronization group state, port masks are indexed by SSP index. */
struct ssp_sync_group {
	struct ssp_sync_desc desc;
	uint8_t clk_ready;	/**< configured ports waiting for SSE/SFRMEN */
	uint8_t clk_running;	/**< ports with SSE/SFRMEN set by the group */
	uint8_t ready[2];	/**< ports waiting for TXEN/RXEN */
	uint8_t running[2];	/**< ports with TXEN/RXEN set by the group */
	uint8_t stopping[2];	/**< running ports waiting for TXEN/RXEN clear */
	bool link0_powered;	/**< SSP0 powered by the group as clock reference */
	uint32_t timeout_us;	/**< CMDSYNC clear timeout */
	struct k_spinlock lock;
};

static struct ssp_sync_group ssp_sync;

/* Returns the frequency in Hz of the link clock source (MLCS) selected for the port */
static uint32_t dai_ssp_link_clock_freq(struct dai_intel_ssp *dp)
{
	struct dai_intel_ssp_plat_data *ssp = dai_get_plat_data(dp);

	for (int i = 0; i < DAI_INTEL_SSP_NUM_FREQ; i++) {
		if (ssp->fsources[i] == ssp->link_clock) {
			return ssp->ftable[i].freq;
		}
	}

	return 0;
}

/* Returns the mask of ports that are in the group for playback, capture, or both */
static uint32_t ssp_sync_clk_members(void)
{
	return ssp_sync.desc.members[DAI_DIR_PLAYBACK] | ssp_sync.desc.members[DAI_DIR_CAPTURE];
}

/* The group cannot be redefined while any of its ports is configured or started */
static bool ssp_sync_is_busy(void)
{
	return ssp_sync.clk_ready || ssp_sync.clk_running ||
	       ssp_sync.ready[DAI_DIR_PLAYBACK] || ssp_sync.ready[DAI_DIR_CAPTURE] ||
	       ssp_sync.running[DAI_DIR_PLAYBACK] || ssp_sync.running[DAI_DIR_CAPTURE];
}

static bool ssp_sync_is_member(struct dai_intel_ssp *dp, int dir)
{
	uint32_t port = dai_get_plat_data(dp)->ssp_index;

	return port < DAI_INTEL_SSP_NUM_INST &&
	       (ssp_sync.desc.members[dir] & BIT(port)) &&
	       ssp_sync.desc.fifo[dir][port] == dp->tdm_slot_group;
}

bool ssp_sync_is_clk_member(struct dai_intel_ssp *dp)
{
	uint32_t port = dai_get_plat_data(dp)->ssp_index;

	return port < DAI_INTEL_SSP_NUM_INST && (ssp_sync_clk_members() & BIT(port));
}

int ssp_sync_parse(const struct ssp_intel_sync_ctl *sync)
{
	struct ssp_sync_desc desc;
	k_spinlock_key_t key;
	uint32_t members;
	int ret = 0;

	/* desc is compared with memcmp() -- zero unused ports and padding */
	memset(&desc, 0, sizeof(desc));

	/* count 0 dissolves the group */
	if (sync->count) {
		if (sync->count < 2 || sync->sync_denominator < SSP_SYNC_MIN_DENOMINATOR) {
			LOG_ERR("sync: invalid count %u or denominator %u", sync->count,
				sync->sync_denominator);
			return -EINVAL;
		}

		desc.denominator = sync->sync_denominator;
	}

	for (uint32_t i = 0; i < sync->count; i++) {
		const struct ssp_intel_node_ctl *node = &sync->nodes[i];
		union dai_intel_ipc4_connector_node_id id = { .dw = node->node_id };
		uint32_t port = SSP_V_INDEX_PORT(id.f.v_index);
		uint32_t fifo = SSP_V_INDEX_FIFO(id.f.v_index);
		uint32_t rate = node->sampling_rate;
		int dir;

		if (id.f.dma_type == dai_intel_ipc4_i2s_link_output_class) {
			dir = DAI_DIR_PLAYBACK;
		} else if (id.f.dma_type == dai_intel_ipc4_i2s_link_input_class) {
			dir = DAI_DIR_CAPTURE;
		} else {
			LOG_ERR("sync: node 0x%x is not an I2S gateway", node->node_id);
			return -EINVAL;
		}

		if (port >= DAI_INTEL_SSP_NUM_INST || !ssp_get_device_instance(port) ||
		    fifo >= MIN(I2SIPCMC, I2SOPCMC) || (desc.members[dir] & BIT(port))) {
			LOG_ERR("sync: invalid or duplicated node 0x%x", node->node_id);
			return -EINVAL;
		}

		if (!rate || rate % desc.denominator ||
		    rate / desc.denominator > SSGFS_LCDRM_MAX ||
		    (desc.rate[port] && desc.rate[port] != rate)) {
			LOG_ERR("sync: node 0x%x rate %u not usable with denominator %u",
				node->node_id, rate, desc.denominator);
			return -EINVAL;
		}

		desc.members[dir] |= BIT(port);
		desc.fifo[dir][port] = fifo;
		desc.rate[port] = rate;
	}

	key = k_spin_lock(&ssp_sync.lock);

	/* every port of the group may carry the same TLV in its blob */
	if (!memcmp(&desc, &ssp_sync.desc, sizeof(desc))) {
		goto out;
	}

	if (ssp_sync_is_busy()) {
		LOG_ERR("sync: group in use, cannot be changed");
		ret = -EBUSY;
		goto out;
	}

	/* a configured port has SSE set already, the group would wait for it forever */
	members = desc.members[DAI_DIR_PLAYBACK] | desc.members[DAI_DIR_CAPTURE];
	for (uint32_t port = 0; port < DAI_INTEL_SSP_NUM_INST; port++) {
		if ((members & BIT(port)) && ssp_get_device_instance(port)->is_initialized) {
			LOG_ERR("sync: SSP%u is configured already, cannot join the group", port);
			ret = -EBUSY;
			goto out;
		}
	}

	ssp_sync.desc = desc;
	if (!sync->count) {
		LOG_INF("sync: group dissolved");
		goto out;
	}

	ssp_sync.timeout_us = 2 * USEC_PER_SEC / desc.denominator + SSP_SYNC_TIMEOUT_MARGIN_US;
	LOG_INF("sync: denominator %u, tx ports 0x%x, rx ports 0x%x", desc.denominator,
		desc.members[DAI_DIR_PLAYBACK], desc.members[DAI_DIR_CAPTURE]);
out:
	k_spin_unlock(&ssp_sync.lock, key);

	return ret;
}

static void ssp_sync_write_port(uint32_t port, enum ssp_sync_op op, bool set)
{
	uint32_t base = ssp_get_device_instance(port)->base;
	uint32_t reg, bit_mask, val;

	switch (op) {
	case SSP_SYNC_SSE:
		reg = SSCR0;
		bit_mask = SSCR0_SSE;
		break;
	case SSP_SYNC_SFRMEN:
		reg = SSCR2;
		bit_mask = SSCR2_SFRMEN;
		break;
	case SSP_SYNC_TXEN:
		reg = SSMODyCS(ssp_sync.desc.fifo[DAI_DIR_PLAYBACK][port]);
		bit_mask = SSMODyCS_TXEN;
		break;
	case SSP_SYNC_RXEN:
		reg = SSMIDyCS(ssp_sync.desc.fifo[DAI_DIR_CAPTURE][port]);
		bit_mask = SSMIDyCS_RXEN;
		break;
	default:
		LOG_ERR("invalid op %d", op);
		k_panic();
	}

	val = sys_read32(base + reg);
	sys_write32(set ? val | bit_mask : val & ~bit_mask, base + reg);
}

/* Apply @op to all ports of @mask, held off by CMDSYNC on ports of @cmd_mask until SYNCGO */
static int ssp_sync_run(struct dai_intel_ssp *dp, uint32_t cmd_mask, uint32_t mask,
			enum ssp_sync_op op, bool set)
{
	uint32_t sync_reg = dai_hdamlssp_base(dp) + I2SLSYNC_OFFSET;
	uint32_t keep = ~(I2SLSYNC_CMDSYNC_MASK | I2SLSYNC_SYNCGO | I2SLSYNC_SYNCPU);
	int ret = 0;

	if (cmd_mask) {
		sys_write32((sys_read32(sync_reg) & keep) |
			    (cmd_mask << I2SLSYNC_CMDSYNC_SHIFT), sync_reg);
		k_busy_wait(SSP_SYNC_CMDSYNC_DELAY_US);
	}

	for (uint32_t port = 0; port < DAI_INTEL_SSP_NUM_INST; port++) {
		if (mask & BIT(port)) {
			ssp_sync_write_port(port, op, set);
		}
	}

	if (cmd_mask) {
		/* leave CMDSYNC armed, HW clears it at the sync event */
		sys_write32((sys_read32(sync_reg) & ~I2SLSYNC_SYNCPU) | I2SLSYNC_SYNCGO,
			    sync_reg);
		ret = dai_ssp_poll_for_register_delay(sync_reg, I2SLSYNC_CMDSYNC_MASK, 0,
						      ssp_sync.timeout_us);
	}

	LOG_INF("sync: op %d %s ports 0x%x, cmdsync 0x%x", op, set ? "set" : "clear", mask,
		cmd_mask);

	return ret;
}

static int ssp_sync_setup_frame_counter(struct dai_intel_ssp *dp)
{
	uint32_t sync_reg = dai_hdamlssp_base(dp) + I2SLSYNC_OFFSET;
	uint32_t link_clock = dai_get_plat_data(dp)->link_clock;
	uint32_t freq = dai_ssp_link_clock_freq(dp);
	struct dai_intel_ssp_plat_data *ssp0 = ssp_get_device_instance(0);
	uint32_t old, period;
	uint64_t timeout_us;

	if (!freq || freq < ssp_sync.desc.denominator ||
	    freq / ssp_sync.desc.denominator - 1 > I2SLSYNC_SYNCPRD_MASK) {
		LOG_ERR("sync: link clock %u Hz unusable for denominator %u", freq,
			ssp_sync.desc.denominator);
		return -EINVAL;
	}

	if (freq % ssp_sync.desc.denominator) {
		LOG_WRN("sync: link clock %u Hz is not a multiple of %u Hz", freq,
			ssp_sync.desc.denominator);
	}

	/*
	 * Link instance 0 is the synchronization reference: its I2SxLVSCTL.MLCS
	 * must match the synchronized links even if SSP0 itself is idle.
	 */
	if (!ssp0) {
		LOG_ERR("sync: SSP0 is not available");
		return -ENODEV;
	}

	if (ssp0->acquire_count && ssp0->link_clock != link_clock) {
		LOG_ERR("sync: SSP0 in use with link clock %u, group needs %u",
			ssp0->link_clock, link_clock);
		return -EBUSY;
	}

	/* I2S0LVSCTL is not accessible while SSP0 is powered down */
	if (!ssp0->acquire_count && !ssp_sync.link0_powered) {
		dai_ssp_pm_runtime_en_ssp_power(dp, 0);
		ssp_sync.link0_powered = true;
	}

	sys_write32((sys_read32(ssp0->i2svss_base + I2SLCTL_OFFSET) & ~I2CLCTL_MLCS(0x7)) |
		    I2CLCTL_MLCS(link_clock), ssp0->i2svss_base + I2SLCTL_OFFSET);

	period = freq / ssp_sync.desc.denominator - 1;
	old = sys_read32(sync_reg);

	/* HW applies the new period on the 2nd sync event of the current period */
	timeout_us = 2ULL * USEC_PER_SEC * (MAX(old & I2SLSYNC_SYNCPRD_MASK, period) + 1) / freq +
		     SSP_SYNC_TIMEOUT_MARGIN_US;

	sys_write32((old & ~(I2SLSYNC_SYNCPRD_MASK | I2SLSYNC_CMDSYNC_MASK | I2SLSYNC_SYNCGO)) |
		    period | I2SLSYNC_SYNCPU, sync_reg);

	LOG_INF("sync: global frame period %u link clocks", period + 1);

	return dai_ssp_poll_for_register_delay(sync_reg, I2SLSYNC_SYNCPU, 0, timeout_us);
}

/* start pending TXEN/RXEN when all ports of the direction asked and have frames running */
static int ssp_sync_try_start(struct dai_intel_ssp *dp, int dir)
{
	uint32_t members = ssp_sync.desc.members[dir];
	uint32_t ready = ssp_sync.ready[dir];
	int ret;

	if (!ready || (ready | ssp_sync.running[dir]) != members ||
	    (ssp_sync.clk_running & members) != members) {
		return 0;
	}

	ret = ssp_sync_run(dp, ready, ready,
			   dir == DAI_DIR_PLAYBACK ? SSP_SYNC_TXEN : SSP_SYNC_RXEN, true);
	ssp_sync.running[dir] |= ready;
	ssp_sync.ready[dir] = 0;

	return ret;
}

/* clear TXEN/RXEN when all running ports of the direction asked to stop */
static int ssp_sync_try_stop(struct dai_intel_ssp *dp, int dir)
{
	uint32_t running = ssp_sync.running[dir];
	int ret;

	if (!running || ssp_sync.stopping[dir] != running) {
		return 0;
	}

	ret = ssp_sync_run(dp, running, running,
			   dir == DAI_DIR_PLAYBACK ? SSP_SYNC_TXEN : SSP_SYNC_RXEN, false);
	ssp_sync.running[dir] = 0;
	ssp_sync.stopping[dir] = 0;

	return ret;
}

static int ssp_sync_start_clocks(struct dai_intel_ssp *dp)
{
	uint32_t link_clock = dai_get_plat_data(dp)->link_clock;
	uint32_t ready = ssp_sync.clk_ready;
	uint32_t provider = 0;
	int ret;

	for (uint32_t port = 0; port < DAI_INTEL_SSP_NUM_INST; port++) {
		struct dai_intel_ssp_plat_data *ssp;

		if (!(ssp_sync_clk_members() & BIT(port))) {
			continue;
		}

		ssp = ssp_get_device_instance(port);
		if (ssp->link_clock != link_clock) {
			LOG_ERR("sync: SSP%u link clock %u differs from %u", port,
				ssp->link_clock, link_clock);
			return -EINVAL;
		}

		if ((ready & BIT(port)) && !(sys_read32(ssp->base + SSCR1) & SSCR1_SFRMDIR)) {
			provider |= BIT(port);
		}
	}

	/* a consumer's external clock may not run yet and would stall the sync */
	ret = ssp_sync_run(dp, provider, ready, SSP_SYNC_SSE, true);
	if (ret) {
		return ret;
	}

	ret = ssp_sync_run(dp, provider, ready, SSP_SYNC_SFRMEN, true);
	if (ret) {
		return ret;
	}

	ssp_sync.clk_running |= ready;
	ssp_sync.clk_ready = 0;

	ret = ssp_sync_try_start(dp, DAI_DIR_PLAYBACK);
	if (ret) {
		return ret;
	}

	return ssp_sync_try_start(dp, DAI_DIR_CAPTURE);
}

/*
 * Called on port configuration instead of setting SSE.
 * Returns 1 when the port belongs to the group, 0 when not, negative on error.
 */
int ssp_sync_port_enable(struct dai_intel_ssp *dp)
{
	uint32_t port = dai_get_plat_data(dp)->ssp_index;
	k_spinlock_key_t key;
	int ret;

	key = k_spin_lock(&ssp_sync.lock);

	if (!ssp_sync_is_clk_member(dp)) {
		ret = 0;
		goto out;
	}

	if (!ssp_sync.clk_ready && !ssp_sync.clk_running) {
		ret = ssp_sync_setup_frame_counter(dp);
		if (ret) {
			goto out;
		}
	}

	sys_write32(ssp_sync.desc.rate[port] / ssp_sync.desc.denominator, dai_base(dp) + SSGFS);
	ssp_sync.clk_ready |= BIT(port);

	if ((ssp_sync.clk_ready | ssp_sync.clk_running) != ssp_sync_clk_members()) {
		LOG_INF("SSP%u: sync clock start deferred, ready 0x%x", port, ssp_sync.clk_ready);
		ret = 1;
		goto out;
	}

	ret = ssp_sync_start_clocks(dp);
	if (!ret) {
		ret = 1;
	}
out:
	k_spin_unlock(&ssp_sync.lock, key);

	return ret;
}

/* Returns true when TXEN/RXEN of this DAI is handled by the sync group */
bool ssp_sync_start(struct dai_intel_ssp *dp, int dir)
{
	uint32_t port = dai_get_plat_data(dp)->ssp_index;
	k_spinlock_key_t key;

	key = k_spin_lock(&ssp_sync.lock);

	if (!ssp_sync_is_member(dp, dir)) {
		k_spin_unlock(&ssp_sync.lock, key);
		return false;
	}

	if (ssp_sync.running[dir] & BIT(port)) {
		/* the deferred stop did not happen yet, TXEN/RXEN is still set */
		ssp_sync.stopping[dir] &= ~BIT(port);
	} else {
		ssp_sync.ready[dir] |= BIT(port);
		if (ssp_sync_try_start(dp, dir)) {
			LOG_ERR("SSP%u: sync start timeout", port);
		} else if (ssp_sync.ready[dir]) {
			LOG_INF("SSP%u: sync start deferred, ready 0x%x", port,
				ssp_sync.ready[dir]);
		}
	}

	k_spin_unlock(&ssp_sync.lock, key);

	return true;
}

/*
 * Returns true when TXEN/RXEN of this DAI is handled by the sync group,
 * @disabled tells if TXEN/RXEN is cleared already or the stop is deferred.
 */
bool ssp_sync_stop(struct dai_intel_ssp *dp, int dir, bool *disabled)
{
	uint32_t port = dai_get_plat_data(dp)->ssp_index;
	k_spinlock_key_t key;

	key = k_spin_lock(&ssp_sync.lock);

	if (!ssp_sync_is_member(dp, dir)) {
		k_spin_unlock(&ssp_sync.lock, key);
		return false;
	}

	*disabled = true;
	ssp_sync.ready[dir] &= ~BIT(port);

	if (ssp_sync.running[dir] & BIT(port)) {
		ssp_sync.stopping[dir] |= BIT(port);
		if (ssp_sync_try_stop(dp, dir)) {
			LOG_ERR("SSP%u: sync stop timeout", port);
		}

		if (ssp_sync.running[dir] & BIT(port)) {
			LOG_INF("SSP%u: sync stop deferred, stopping 0x%x", port,
				ssp_sync.stopping[dir]);
			*disabled = false;
		}
	}

	k_spin_unlock(&ssp_sync.lock, key);

	return true;
}

/*
 * Drops a released port from the group runtime state.
 * Returns true when it is SSP0 and must stay powered as the clock reference of the group.
 */
bool ssp_sync_port_release(struct dai_intel_ssp *dp)
{
	uint32_t port = dai_get_plat_data(dp)->ssp_index;
	bool keep_link0 = false;
	k_spinlock_key_t key;

	if (port >= DAI_INTEL_SSP_NUM_INST) {
		return false;
	}

	key = k_spin_lock(&ssp_sync.lock);

	ssp_sync.clk_ready &= ~BIT(port);
	ssp_sync.clk_running &= ~BIT(port);

	for (int dir = DAI_DIR_PLAYBACK; dir <= DAI_DIR_CAPTURE; dir++) {
		/* the deferred stop of a released port will not come anymore */
		if (ssp_sync.running[dir] & BIT(port)) {
			ssp_sync_write_port(port, dir == DAI_DIR_PLAYBACK ? SSP_SYNC_TXEN :
					    SSP_SYNC_RXEN, false);
		}

		ssp_sync.ready[dir] &= ~BIT(port);
		ssp_sync.running[dir] &= ~BIT(port);
		ssp_sync.stopping[dir] &= ~BIT(port);
		ssp_sync_try_stop(dp, dir);
	}

	if (ssp_sync.clk_ready || ssp_sync.clk_running) {
		/* the remaining ports of the group still need SSP0 */
		if (port == 0) {
			ssp_sync.link0_powered = true;
			keep_link0 = true;
		}
	} else if (ssp_sync.link0_powered) {
		struct dai_intel_ssp_plat_data *ssp0 = ssp_get_device_instance(0);

		ssp_sync.link0_powered = false;
		/* SSP0 being released is powered off by ssp_release_ip() */
		if (port != 0 && ssp0 && !ssp0->acquire_count) {
			uint32_t reg = ssp0->i2svss_base + I2SLCTL_OFFSET;

			/* restore default XTAL clock source, as ssp_release_ip() does */
			sys_write32((sys_read32(reg) & ~I2CLCTL_MLCS(0x7)) |
				    I2CLCTL_MLCS(DAI_INTEL_SSP_CLOCK_XTAL_OSCILLATOR), reg);
			dai_ssp_pm_runtime_dis_ssp_power(dp, 0);
		}
	}

	k_spin_unlock(&ssp_sync.lock, key);

	return keep_link0;
}
