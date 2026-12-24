/*
 * Copyright (c) 2026 Baochip contributors
 * Copyright (c) 2026 Armstrong Subero
 * Copyright (c) 2024-2026 CrossBar, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Public key engine of the security engine (SCE) of the Baochip bao1x.
 *
 * The sequences of the engine follow the PKE driver of the Dabao SDK, which is a port of
 * the driver of the CrossBar Daric SDK.
 *
 * The engine works on segments of the RAM of the SCE: one for the constants of a curve
 * or a modulus, which the scalar of a multiplication shares, one for its operands and
 * one for its result. A function of the engine leaves its result in the form that the
 * next function takes, and a DMA channel inside the SCE copies it back to the operands.
 */

#define DT_DRV_COMPAT baochip_bao1x_pke

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <bao1x_sce.h>

#include "bao1x_pke.h"

LOG_MODULE_REGISTER(bao1x_pke, CONFIG_BAO1X_PKE_LOG_LEVEL);

/* Registers of the SCE */
#define SCE_SCEMODE        0x00U
#define SCE_SUBCLKEN       0x04U
#define SCE_SUBCLKEN_ALL   GENMASK(4, 0)
#define SCE_BUSYSR         0x10U
#define SCE_BUSYSR_RAMCLR  BIT(8)
#define SCE_DONEFR         0x14U
#define SCE_DONEFR_ICH     BIT(5)
#define SCE_RESETRAM       0x1cU
#define SCE_RESETRAM_CTRL  0x5aU
#define SCE_RESETRAM_CLEAR 0xa5U
#define SCE_FIFOEN         0x30U

/* Registers of the DMA of the SCE: the channel that copies from segment to segment */
#define SDMA_START          0x00U
#define SDMA_START_ICH      0x5aU
#define SDMA_ICH_OPT        0x50U
#define SDMA_ICH_SEGID      0x54U
#define SDMA_ICH_SEGID_READ GENMASK(15, 8)
#define SDMA_ICH_SEGID_WRITE GENMASK(7, 0)
#define SDMA_ICH_ADDR_R     0x58U
#define SDMA_ICH_ADDR_W     0x5cU
#define SDMA_ICH_SIZE       0x60U

#define SEGID_PIB 9U
#define SEGID_POB 11U

/* Registers of the engine */
#define PKE_CRFUNC      0x00U
#define PKE_AR          0x04U
#define PKE_AR_START    0x5aU
#define PKE_SRMFSM      0x08U
#define PKE_SRMFSM_INV  BIT(8)
#define PKE_FR          0x0cU
#define PKE_FR_DONE     BIT(0)
#define PKE_FR_ALL      GENMASK(3, 0)
#define PKE_OPTNW       0x10U
#define PKE_OPTEW       0x14U
#define PKE_OPTLTX      0x1cU
#define PKE_OPTMASK     0x20U
#define PKE_MIMMCR      0x24U
#define PKE_MIMMCR_1MUL 0x100U
#define PKE_MIMMCR_4MUL 0x103U
#define PKE_PCON        0x30U
#define PKE_PIB0        0x34U
#define PKE_PIB1        0x38U
#define PKE_PKB         0x3cU
#define PKE_POB         0x40U
#define PKE_OPT_MASK    GENMASK(13, 0)

/* Functions of the engine */
#define FN_ECINIT  0x01U
#define FN_ECI2MD  0x04U
#define FN_ECPA    0x05U
#define FN_ECPD    0x06U
#define FN_ECM2I   0x07U
#define FN_ECPM    0x0bU
#define FN_RSAINIT 0x11U
#define FN_RSAMM   0x12U
#define FN_MODINV  0x18U
#define FN_RSAMA   0x19U
#define FN_RSAMS   0x1aU
#define FN_INVINIT 0xfeU

/* Segments of the engine in the RAM of the SCE, from the first one on, in words */
#define SEG_PCON      0x000U
#define SEG_PKB       0x000U
#define SEG_PIB       0x100U
#define SEG_POB       0x300U
#define SEG_PIB_WORDS 512U
#define SEG_POB_WORDS 256U

/* The size at which a multiplication of one multiplier clears the cache of the engine */
#define FLUSH_BITS 6144U

#define OP_TIMEOUT_US     2000000U
#define RAMCLR_TIMEOUT_US 100000U
#define ICH_TIMEOUT_US    100000U
#define INV_TIMEOUT_US    200000U

struct bao1x_pke_config {
	uintptr_t pke_addr;
	uintptr_t ctrl_addr;
	uintptr_t sdma_addr;
	uintptr_t ram_addr;
	size_t ram_size;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
};

struct bao1x_pke_data {
	mm_reg_t pke;
	mm_reg_t ctrl;
	mm_reg_t sdma;
	mm_reg_t ram;
};

static const uint32_t secp256r1_p_a[] = {
	0xffffffffU, 0xffffffffU, 0xffffffffU, 0x00000000U, 0x00000000U, 0x00000000U,
	0x00000001U, 0xffffffffU, 0xfffffffcU, 0xffffffffU, 0xffffffffU, 0x00000000U,
	0x00000000U, 0x00000000U, 0x00000001U, 0xffffffffU,
};

static const uint32_t secp256r1_b[] = {
	0x27d2604bU, 0x3bce3c3eU, 0xcc53b0f6U, 0x651d06b0U, 0x769886bcU, 0xb3ebbd55U,
	0xaa3a93e7U, 0x5ac635d8U,
};

static const uint32_t secp256r1_n[] = {
	0xfc632551U, 0xf3b9cac2U, 0xa7179e84U, 0xbce6faadU, 0xffffffffU, 0xffffffffU,
	0x00000000U, 0xffffffffU,
};

static const uint32_t secp256r1_g[] = {
	0xd898c296U, 0xf4a13945U, 0x2deb33a0U, 0x77037d81U, 0x63a440f2U, 0xf8bce6e5U,
	0xe12c4247U, 0x6b17d1f2U, 0x37bf51f5U, 0xcbb64068U, 0x6b315eceU, 0x2bce3357U,
	0x7c0f9e16U, 0x8ee7eb4aU, 0xfe1a7f9bU, 0x4fe342e2U,
};

static const uint32_t secp256k1_p_a[] = {
	0xfffffc2fU, 0xfffffffeU, 0xffffffffU, 0xffffffffU, 0xffffffffU, 0xffffffffU,
	0xffffffffU, 0xffffffffU, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
	0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
};

static const uint32_t secp256k1_b[] = {
	0x00000007U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
	0x00000000U, 0x00000000U,
};

static const uint32_t secp256k1_n[] = {
	0xd0364141U, 0xbfd25e8cU, 0xaf48a03bU, 0xbaaedce6U, 0xfffffffeU, 0xffffffffU,
	0xffffffffU, 0xffffffffU,
};

static const uint32_t secp256k1_g[] = {
	0x16f81798U, 0x59f2815bU, 0x2dce28d9U, 0x029bfcdbU, 0xce870b07U, 0x55a06295U,
	0xf9dcbbacU, 0x79be667eU, 0xfb10d4b8U, 0x9c47d08fU, 0xa6855419U, 0xfd17b448U,
	0x0e1108a8U, 0x5da4fbfcU, 0x26a3c465U, 0x483ada77U,
};

static const uint32_t secp384r1_p_a[] = {
	0xffffffffU, 0x00000000U, 0x00000000U, 0xffffffffU, 0xfffffffeU, 0xffffffffU,
	0xffffffffU, 0xffffffffU, 0xffffffffU, 0xffffffffU, 0xffffffffU, 0xffffffffU,
	0xfffffffcU, 0x00000000U, 0x00000000U, 0xffffffffU, 0xfffffffeU, 0xffffffffU,
	0xffffffffU, 0xffffffffU, 0xffffffffU, 0xffffffffU, 0xffffffffU, 0xffffffffU,
};

static const uint32_t secp384r1_b[] = {
	0xd3ec2aefU, 0x2a85c8edU, 0x8a2ed19dU, 0xc656398dU, 0x5013875aU, 0x0314088fU,
	0xfe814112U, 0x181d9c6eU, 0xe3f82d19U, 0x988e056bU, 0xe23ee7e4U, 0xb3312fa7U,
};

static const uint32_t secp384r1_n[] = {
	0xccc52973U, 0xecec196aU, 0x48b0a77aU, 0x581a0db2U, 0xf4372ddfU, 0xc7634d81U,
	0xffffffffU, 0xffffffffU, 0xffffffffU, 0xffffffffU, 0xffffffffU, 0xffffffffU,
};

static const uint32_t secp384r1_g[] = {
	0x72760ab7U, 0x3a545e38U, 0xbf55296cU, 0x5502f25dU, 0x82542a38U, 0x59f741e0U,
	0x8ba79b98U, 0x6e1d3b62U, 0xf320ad74U, 0x8eb1c71eU, 0xbe8b0537U, 0xaa87ca22U,
	0x90ea0e5fU, 0x7a431d7cU, 0x1d7e819dU, 0x0a60b1ceU, 0xb5f0b8c0U, 0xe9da3113U,
	0x289a147cU, 0xf8f41dbdU, 0x9292dc29U, 0x5d9e98bfU, 0x96262c6fU, 0x3617de4aU,
};

static const struct bao1x_pke_curve bao1x_pke_curves[BAO1X_PKE_NUM_CURVES] = {
	[BAO1X_PKE_SECP256R1] = {
		.words = 8U,
		.p_a = secp256r1_p_a,
		.b = secp256r1_b,
		.n = secp256r1_n,
		.g = secp256r1_g,
	},
	[BAO1X_PKE_SECP256K1] = {
		.words = 8U,
		.p_a = secp256k1_p_a,
		.b = secp256k1_b,
		.n = secp256k1_n,
		.g = secp256k1_g,
	},
	[BAO1X_PKE_SECP384R1] = {
		.words = 12U,
		.p_a = secp384r1_p_a,
		.b = secp384r1_b,
		.n = secp384r1_n,
		.g = secp384r1_g,
	},
};

const struct bao1x_pke_curve *bao1x_pke_curve_get(enum bao1x_pke_curve_id id)
{
	return &bao1x_pke_curves[id];
}

static inline uint32_t pke_read(const struct device *dev, uint32_t reg)
{
	struct bao1x_pke_data *data = dev->data;

	return sys_read32(data->pke + reg);
}

static inline void pke_write(const struct device *dev, uint32_t reg, uint32_t val)
{
	struct bao1x_pke_data *data = dev->data;

	sys_write32(val, data->pke + reg);
}

static void seg_write(const struct device *dev, uint32_t seg, const uint32_t *src, uint32_t words)
{
	struct bao1x_pke_data *data = dev->data;

	for (uint32_t i = 0U; i < words; i++) {
		sys_write32(src[i], data->ram + (4U * (seg + i)));
	}
}

static void seg_zero(const struct device *dev, uint32_t seg, uint32_t words)
{
	struct bao1x_pke_data *data = dev->data;

	for (uint32_t i = 0U; i < words; i++) {
		sys_write32(0U, data->ram + (4U * (seg + i)));
	}
}

static void seg_read(const struct device *dev, uint32_t seg, uint32_t *dst, uint32_t words)
{
	struct bao1x_pke_data *data = dev->data;

	for (uint32_t i = 0U; i < words; i++) {
		dst[i] = sys_read32(data->ram + (4U * (seg + i)));
	}
}

static uint32_t bn_bits(const uint32_t *x, uint32_t words)
{
	while (words > 0U && x[words - 1U] == 0U) {
		words--;
	}

	return words == 0U ? 0U : (32U * words) - __builtin_clz(x[words - 1U]);
}

static int ram_clear_wait(const struct device *dev)
{
	struct bao1x_pke_data *data = dev->data;

	if (!WAIT_FOR((sys_read32(data->ctrl + SCE_BUSYSR) & SCE_BUSYSR_RAMCLR) == 0U,
		      RAMCLR_TIMEOUT_US, k_busy_wait(1))) {
		return -ETIMEDOUT;
	}

	return 0;
}

/*
 * Reset the control state of the SCE and clear its RAM, which the engine needs before
 * every operation. The other blocks of the SCE keep their clocks and their FIFOs, and
 * lose what they had in the RAM, which the count of the clears tells them.
 */
static int sce_prepare(const struct device *dev)
{
	struct bao1x_pke_data *data = dev->data;
	const uint32_t fifoen = sys_read32(data->ctrl + SCE_FIFOEN);
	int ret;

	sys_write32(0U, data->ctrl + SCE_SCEMODE);
	sys_write32(SCE_SUBCLKEN_ALL, data->ctrl + SCE_SUBCLKEN);
	sys_write32(SCE_RESETRAM_CTRL, data->ctrl + SCE_RESETRAM);
	ret = ram_clear_wait(dev);
	if (ret != 0) {
		return ret;
	}

	sys_write32(0U, data->ctrl + SCE_SCEMODE);
	sys_write32(SCE_SUBCLKEN_ALL, data->ctrl + SCE_SUBCLKEN);
	sys_write32(fifoen, data->ctrl + SCE_FIFOEN);
	sys_write32(SCE_RESETRAM_CLEAR, data->ctrl + SCE_RESETRAM);
	bao1x_sce_cleared();

	return ram_clear_wait(dev);
}

static int pke_run(const struct device *dev, uint32_t fn)
{
	pke_write(dev, PKE_CRFUNC, fn);
	pke_write(dev, PKE_FR, PKE_FR_ALL);
	pke_write(dev, PKE_AR, PKE_AR_START);

	if (!WAIT_FOR((pke_read(dev, PKE_FR) & PKE_FR_DONE) != 0U, OP_TIMEOUT_US, k_busy_wait(1))) {
		LOG_ERR("Function 0x%02x timed out", fn);
		return -ETIMEDOUT;
	}

	pke_write(dev, PKE_FR, pke_read(dev, PKE_FR) | PKE_FR_DONE);

	return 0;
}

/* Copy the result of a function to the operands, at an offset in words */
static int pob_to_pib(const struct device *dev, uint32_t offset, uint32_t words)
{
	struct bao1x_pke_data *data = dev->data;

	sys_write32(0U, data->sdma + SDMA_ICH_OPT);
	sys_write32(FIELD_PREP(SDMA_ICH_SEGID_READ, SEGID_POB) |
			    FIELD_PREP(SDMA_ICH_SEGID_WRITE, SEGID_PIB),
		    data->sdma + SDMA_ICH_SEGID);
	sys_write32(0U, data->sdma + SDMA_ICH_ADDR_R);
	sys_write32(offset, data->sdma + SDMA_ICH_ADDR_W);
	sys_write32(words, data->sdma + SDMA_ICH_SIZE);
	sys_write32(SDMA_START_ICH, data->sdma + SDMA_START);

	if (!WAIT_FOR((sys_read32(data->ctrl + SCE_DONEFR) & SCE_DONEFR_ICH) != 0U, ICH_TIMEOUT_US,
		      k_busy_wait(1))) {
		LOG_ERR("Copy timed out");
		return -ETIMEDOUT;
	}

	sys_write32(sys_read32(data->ctrl + SCE_DONEFR) | SCE_DONEFR_ICH, data->ctrl + SCE_DONEFR);

	return 0;
}

/* Give the engine a curve: p, a and two to the power of the bits of p */
static int curve_load(const struct device *dev, const struct bao1x_pke_curve *curve)
{
	const uint32_t words = curve->words;
	const uint32_t bits = bn_bits(curve->p_a, words);
	int ret;

	ret = sce_prepare(dev);
	if (ret != 0) {
		return ret;
	}

	pke_write(dev, PKE_MIMMCR, 0U);
	pke_write(dev, PKE_OPTMASK, 0U);
	pke_write(dev, PKE_OPTNW, bits & PKE_OPT_MASK);
	pke_write(dev, PKE_OPTEW, 0U);
	pke_write(dev, PKE_OPTLTX, 0U);

	seg_zero(dev, SEG_PCON, (3U * words) + 2U);
	seg_write(dev, SEG_PCON, curve->p_a, 2U * words);
	seg_write(dev, SEG_PCON + (2U * words) + (bits / 32U),
		  (const uint32_t[]){BIT(bits % 32U)}, 1U);
	pke_write(dev, PKE_PCON, 0U);

	return pke_run(dev, FN_ECINIT);
}

static void point_load(const struct device *dev, const struct bao1x_pke_curve *curve,
		       const uint32_t *point)
{
	seg_write(dev, SEG_PIB, point, curve->words);
	seg_write(dev, SEG_PIB + curve->words, &point[curve->words], curve->words);
}

static void point_read(const struct device *dev, const struct bao1x_pke_curve *curve,
		       uint32_t *point)
{
	seg_read(dev, SEG_POB, point, curve->words);
	seg_read(dev, SEG_POB + curve->words, &point[curve->words], curve->words);
}

static int point_double(const struct device *dev, const struct bao1x_pke_curve *curve,
			const uint32_t *p, uint32_t *out)
{
	const uint32_t jacobian = 3U * curve->words;
	int ret;

	ret = curve_load(dev, curve);
	if (ret != 0) {
		return ret;
	}

	point_load(dev, curve, p);
	pke_write(dev, PKE_PIB0, 0U);
	pke_write(dev, PKE_POB, 0U);

	ret = pke_run(dev, FN_ECI2MD);
	if (ret == 0) {
		ret = pob_to_pib(dev, 0U, jacobian);
	}
	if (ret == 0) {
		ret = pke_run(dev, FN_ECPD);
	}
	if (ret == 0) {
		ret = pob_to_pib(dev, 0U, jacobian);
	}
	if (ret == 0) {
		ret = pke_run(dev, FN_ECM2I);
	}
	if (ret == 0) {
		point_read(dev, curve, out);
	}

	return ret;
}

int bao1x_pke_point_mul(const struct device *dev, const struct bao1x_pke_curve *curve,
			const uint32_t *k, const uint32_t *p, uint32_t *out)
{
	const uint32_t jacobian = 3U * curve->words;
	const uint32_t bits = bn_bits(k, curve->words);
	int ret;

	if (bits == 0U) {
		return -EINVAL;
	}

	if (bits == 1U) {
		/* The ladder of the engine gives a wrong result for a scalar of one */
		memmove(out, p, 2U * curve->words * sizeof(uint32_t));
		return 0;
	}

	ret = curve_load(dev, curve);
	if (ret != 0) {
		return ret;
	}

	pke_write(dev, PKE_OPTEW, bits & PKE_OPT_MASK);
	seg_write(dev, SEG_PKB, k, curve->words);
	point_load(dev, curve, p);
	pke_write(dev, PKE_PKB, 0U);
	pke_write(dev, PKE_PIB0, 0U);
	pke_write(dev, PKE_POB, 0U);

	/* The ladder takes the point and its double, in the form of the engine */
	ret = pke_run(dev, FN_ECI2MD);
	if (ret == 0) {
		ret = pob_to_pib(dev, 0U, jacobian);
	}
	if (ret == 0) {
		ret = pke_run(dev, FN_ECPD);
	}
	if (ret == 0) {
		ret = pob_to_pib(dev, jacobian, jacobian);
	}
	if (ret == 0) {
		pke_write(dev, PKE_PIB1, jacobian);
		ret = pke_run(dev, FN_ECPM);
	}
	if (ret == 0) {
		ret = pob_to_pib(dev, 0U, jacobian);
	}
	if (ret == 0) {
		ret = pke_run(dev, FN_ECM2I);
	}
	if (ret == 0) {
		point_read(dev, curve, out);
	}

	return ret;
}

int bao1x_pke_point_add(const struct device *dev, const struct bao1x_pke_curve *curve,
			const uint32_t *a, const uint32_t *b, uint32_t *out)
{
	const uint32_t jacobian = 3U * curve->words;
	int ret;

	if (memcmp(a, b, 2U * curve->words * sizeof(uint32_t)) == 0) {
		/* The addition of the engine does not double */
		return point_double(dev, curve, a, out);
	}

	ret = curve_load(dev, curve);
	if (ret != 0) {
		return ret;
	}

	point_load(dev, curve, a);
	pke_write(dev, PKE_PIB0, 0U);
	pke_write(dev, PKE_POB, 0U);
	ret = pke_run(dev, FN_ECI2MD);
	if (ret == 0) {
		ret = pob_to_pib(dev, jacobian, jacobian);
	}
	if (ret == 0) {
		point_load(dev, curve, b);
		pke_write(dev, PKE_PIB0, 0U);
		ret = pke_run(dev, FN_ECI2MD);
	}
	if (ret == 0) {
		ret = pob_to_pib(dev, 0U, jacobian);
	}
	if (ret == 0) {
		pke_write(dev, PKE_PIB0, 0U);
		pke_write(dev, PKE_PIB1, jacobian);
		ret = pke_run(dev, FN_ECPA);
	}
	if (ret == 0) {
		ret = pob_to_pib(dev, 0U, jacobian);
	}
	if (ret == 0) {
		pke_write(dev, PKE_PIB0, 0U);
		ret = pke_run(dev, FN_ECM2I);
	}
	if (ret == 0) {
		point_read(dev, curve, out);
	}

	return ret;
}

/* A multiplication with one multiplier at the largest size, which empties a cache */
static int mul_flush(const struct device *dev)
{
	pke_write(dev, PKE_OPTNW, FLUSH_BITS & PKE_OPT_MASK);
	seg_zero(dev, SEG_PIB, FLUSH_BITS / 32U);
	pke_write(dev, PKE_PIB0, 0U);
	pke_write(dev, PKE_PIB1, FLUSH_BITS / 32U);
	pke_write(dev, PKE_MIMMCR, PKE_MIMMCR_1MUL);
	pke_write(dev, PKE_POB, 0U);

	return pke_run(dev, FN_RSAMM);
}

/*
 * Give the engine a modulus. Returns the words between the two operands of a
 * multiplication, or a negative error.
 */
static int mod_load(const struct device *dev, const uint32_t *n, uint32_t words, bool mul)
{
	const uint32_t bits = bn_bits(n, words);
	const uint32_t even = ROUND_UP(words, 2U);
	uint32_t pad = 0U;
	int ret;

	ret = sce_prepare(dev);
	if (ret != 0) {
		return ret;
	}

	pke_write(dev, PKE_OPTLTX, 0U);
	pke_write(dev, PKE_OPTMASK, mul ? 0U : 1U);

	if (mul) {
		ret = mul_flush(dev);
		if (ret != 0) {
			return ret;
		}

		pke_write(dev, PKE_MIMMCR, PKE_MIMMCR_4MUL);
	} else {
		pke_write(dev, PKE_MIMMCR, 0U);
	}

	pke_write(dev, PKE_OPTNW, bits & PKE_OPT_MASK);
	pke_write(dev, PKE_PCON, 0U);
	seg_write(dev, SEG_PCON, n, words);
	/* Two to the power of the bits of the modulus goes after it, at an even word */
	seg_zero(dev, SEG_PCON + even, (bits / 32U) + 2U);
	seg_write(dev, SEG_PCON + even + (bits / 32U), (const uint32_t[]){BIT(bits % 32U)}, 1U);

	ret = pke_run(dev, FN_RSAINIT);
	if (ret != 0) {
		return ret;
	}

	if (mul && (bits % 256U) != 0U) {
		/* The four multipliers work on numbers of a multiple of 256 bits */
		pke_write(dev, PKE_OPTNW, ROUND_UP(bits, 256U) & PKE_OPT_MASK);
		pad = (ROUND_UP(bits, 256U) / 32U) - words;
	}

	return (int)(pad + even);
}

static int mod_op(const struct device *dev, uint32_t fn, const uint32_t *x, const uint32_t *y,
		  const uint32_t *n, uint32_t words, uint32_t *out)
{
	const bool mul = fn == FN_RSAMM;
	int ret;
	int at;

	at = mod_load(dev, n, words, mul);
	if (at < 0) {
		return at;
	}

	seg_zero(dev, SEG_PIB, SEG_PIB_WORDS);
	seg_zero(dev, SEG_POB, SEG_POB_WORDS);
	seg_write(dev, SEG_PIB, x, words);
	seg_write(dev, SEG_PIB + at, y, words);
	pke_write(dev, PKE_PIB0, 0U);
	pke_write(dev, PKE_PIB1, at);
	pke_write(dev, PKE_POB, 0U);

	ret = pke_run(dev, fn);
	if (ret != 0) {
		return ret;
	}

	seg_read(dev, SEG_POB, out, words);

	return mul ? mul_flush(dev) : 0;
}

int bao1x_pke_mod_add(const struct device *dev, const uint32_t *x, const uint32_t *y,
		      const uint32_t *n, uint32_t words, uint32_t *out)
{
	return mod_op(dev, FN_RSAMA, x, y, n, words, out);
}

int bao1x_pke_mod_sub(const struct device *dev, const uint32_t *x, const uint32_t *y,
		      const uint32_t *n, uint32_t words, uint32_t *out)
{
	return mod_op(dev, FN_RSAMS, x, y, n, words, out);
}

int bao1x_pke_mod_mul(const struct device *dev, const uint32_t *x, const uint32_t *y,
		      const uint32_t *n, uint32_t words, uint32_t *out)
{
	return mod_op(dev, FN_RSAMM, x, y, n, words, out);
}

int bao1x_pke_mod_inv(const struct device *dev, const uint32_t *x, const uint32_t *n,
		      uint32_t words, uint32_t *out)
{
	int ret;

	if (bn_bits(x, words) == 0U) {
		return -EINVAL;
	}

	ret = sce_prepare(dev);
	if (ret != 0) {
		return ret;
	}

	pke_write(dev, PKE_OPTLTX, 0U);
	pke_write(dev, PKE_OPTMASK, 0U);
	pke_write(dev, PKE_MIMMCR, 0U);
	pke_write(dev, PKE_OPTNW, bn_bits(n, words) & PKE_OPT_MASK);
	pke_write(dev, PKE_PCON, 0U);
	seg_zero(dev, SEG_PCON, words + 8U);
	seg_write(dev, SEG_PCON, n, words);
	ret = pke_run(dev, FN_INVINIT);
	if (ret != 0) {
		return ret;
	}

	seg_zero(dev, SEG_PIB, SEG_PIB_WORDS);
	seg_zero(dev, SEG_POB, SEG_POB_WORDS);
	seg_write(dev, SEG_PIB, x, words);
	pke_write(dev, PKE_PIB0, 0U);
	pke_write(dev, PKE_POB, 0U);
	ret = pke_run(dev, FN_MODINV);
	if (ret != 0) {
		return ret;
	}

	/* The engine never reports an inverse of a number that has none */
	if (!WAIT_FOR((pke_read(dev, PKE_SRMFSM) & PKE_SRMFSM_INV) != 0U, INV_TIMEOUT_US,
		      k_busy_wait(1))) {
		return -EINVAL;
	}

	pke_write(dev, PKE_SRMFSM, pke_read(dev, PKE_SRMFSM) | PKE_SRMFSM_INV);
	seg_read(dev, SEG_POB, out, words);

	return 0;
}

void bao1x_pke_lock(const struct device *dev)
{
	ARG_UNUSED(dev);

	bao1x_sce_lock();
}

void bao1x_pke_unlock(const struct device *dev)
{
	/* Leave no key in the RAM of the SCE */
	(void)sce_prepare(dev);
	bao1x_sce_unlock();
}

static int bao1x_pke_init(const struct device *dev)
{
	const struct bao1x_pke_config *cfg = dev->config;
	struct bao1x_pke_data *data = dev->data;

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->clock_dev);
		return -ENODEV;
	}

	device_map(&data->pke, cfg->pke_addr, 0x100U, K_MEM_CACHE_NONE);
	device_map(&data->ctrl, cfg->ctrl_addr, 0x100U, K_MEM_CACHE_NONE);
	device_map(&data->sdma, cfg->sdma_addr, 0x100U, K_MEM_CACHE_NONE);
	device_map(&data->ram, cfg->ram_addr, cfg->ram_size, K_MEM_CACHE_NONE);
	return clock_control_on(cfg->clock_dev, cfg->clock_subsys);
}

#define BAO1X_PKE_INIT(n)                                                                          \
	static const struct bao1x_pke_config bao1x_pke_config_##n = {                              \
		.pke_addr = DT_INST_REG_ADDR_BY_NAME(n, pke),                                      \
		.ctrl_addr = DT_INST_REG_ADDR_BY_NAME(n, ctrl),                                    \
		.sdma_addr = DT_INST_REG_ADDR_BY_NAME(n, sdma),                                    \
		.ram_addr = DT_INST_REG_ADDR_BY_NAME(n, ram),                                      \
		.ram_size = DT_INST_REG_SIZE_BY_NAME(n, ram),                                      \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.clock_subsys = (clock_control_subsys_t)(uintptr_t)DT_INST_CLOCKS_CELL(n, id),     \
	};                                                                                         \
	static struct bao1x_pke_data bao1x_pke_data_##n;                                           \
	DEVICE_DT_INST_DEFINE(n, bao1x_pke_init, NULL, &bao1x_pke_data_##n,                        \
			      &bao1x_pke_config_##n, POST_KERNEL,                                  \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);

DT_INST_FOREACH_STATUS_OKAY(BAO1X_PKE_INIT)
