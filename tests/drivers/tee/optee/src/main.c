/*
 * Copyright (c) 2023 EPAM Systems
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @addtogroup t_optee_driver
 * @{
 * @defgroup t_optee_driver test_optee_driver
 * @}
 */

#include <zephyr/arch/arm64/arm-smccc.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/device.h>

#include <zephyr/drivers/tee.h>
#include <optee_msg.h>
#include <optee_smc.h>
#include <optee_rpc_cmd.h>

#define TEE_OPTEE_CAP_TZ BIT(0)

typedef void (*smc_cb_t)(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
			 unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
			 struct arm_smccc_res *res);

static struct test_call {
	int num;
	int pending;
	smc_cb_t smc_cb;
	uint32_t a0;
	uint32_t a1;
	uint32_t a2;
	uint32_t a3;
	uint32_t a4;
	uint32_t a5;
	uint32_t a6;
	uint32_t a7;
	k_tid_t th_id;
} t_call;

static struct test_call wait_call;
static struct test_call send_call;

void arm_smccc_smc(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
		   unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
		   struct arm_smccc_res *res)
{
	if (a0 == OPTEE_SMC_CALLS_UID) {
		res->a0 = OPTEE_MSG_UID_0;
		res->a1 = OPTEE_MSG_UID_1;
		res->a2 = OPTEE_MSG_UID_2;
		res->a3 = OPTEE_MSG_UID_3;
		return;
	}

	if (a0 == OPTEE_SMC_EXCHANGE_CAPABILITIES) {
		res->a1 = OPTEE_SMC_SEC_CAP_DYNAMIC_SHM;
		return;
	}
	if (a0 == OPTEE_SMC_GET_THREAD_COUNT) {
		res->a1 = 5;
		return;
	}
	if (t_call.pending && t_call.smc_cb) {
		t_call.smc_cb(a0, a1, a2, a3, a4, a5, a6, a7, res);
	}
	if (wait_call.pending && wait_call.smc_cb && (k_current_get() == wait_call.th_id)) {
		wait_call.smc_cb(a0, a1, a2, a3, a4, a5, a6, a7, res);
	}
	if (send_call.pending && send_call.smc_cb) {
		send_call.smc_cb(a0, a1, a2, a3, a4, a5, a6, a7, res);
	}
}

/* Allocate dummy arm_smccc_hvc function for the tests */
void arm_smccc_hvc(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
		   unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
		   struct arm_smccc_res *res)
{
}

ZTEST(optee_test_suite, test_get_version)
{
	int ret;
	struct tee_version_info info;
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	zassert_not_null(dev, "Unable to get dev");

	ret = tee_get_version(dev, NULL);
	zassert_equal(ret, -EINVAL, "tee_get_version failed with code %d", ret);

	ret = tee_get_version(dev, &info);
	zassert_ok(ret, "tee_get_version failed with code %d", ret);
	zassert_equal(info.impl_id, 1, "Wrong impl_id");
	zassert_equal(info.impl_caps, TEE_OPTEE_CAP_TZ, "Wrong impl_caps");
	zassert_equal(info.gen_caps, TEE_GEN_CAP_GP | TEE_GEN_CAP_REG_MEM,
		      "Wrong gen_caps");

	ret = tee_get_version(dev, NULL);
	zassert_equal(ret, -EINVAL, "tee_get_version failed with code %d", ret);
}

void fast_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
	       unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
	       struct arm_smccc_res *res)
{
	t_call.a0 = a0;
	t_call.a1 = a1;
	t_call.a2 = a2;
	t_call.a3 = a3;
	t_call.a4 = a4;
	t_call.a5 = a5;
	t_call.a6 = a6;
	t_call.a7 = a7;

	res->a0 = OPTEE_SMC_RETURN_OK;
}

void fail_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
	       unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
	       struct arm_smccc_res *res)
{
	res->a0 = OPTEE_SMC_RETURN_EBUSY;
}

ZTEST(optee_test_suite, test_fast_calls)
{
	int ret;
	uint32_t session_id;
	struct tee_open_session_arg arg = {};
	struct tee_param param = {};
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = fast_call;

	/* Fail pass */
	ret = tee_open_session(dev, NULL, 0, NULL, &session_id);
	zassert_equal(ret, -EINVAL, "tee_open_session failed with code %d", ret);

	ret = tee_open_session(dev, NULL, 0, NULL, NULL);
	zassert_equal(ret, -EINVAL, "tee_open_session failed with code %d", ret);

	/* Happy pass */
	arg.uuid[0] = 111;
	arg.clnt_uuid[0] = 222;
	arg.clnt_login = TEEC_LOGIN_PUBLIC;
	param.attr = TEE_PARAM_ATTR_TYPE_NONE;
	param.a = 3333;
	ret = tee_open_session(dev, &arg, 1, &param, &session_id);
	zassert_ok(ret, "tee_open_session failed with code %d", ret);

	ret = tee_close_session(dev, session_id);
	zassert_ok(ret, "close_session failed with code %d", ret);
	t_call.pending = 0;
}

ZTEST(optee_test_suite, test_invoke_fn)
{
	int ret;
	uint32_t session_id;
	struct tee_open_session_arg arg = {};
	struct tee_invoke_func_arg invoke_arg = {};
	struct tee_param param = {};
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = fast_call;

	/* Fail pass */
	ret = tee_invoke_func(dev, NULL, 0, NULL);
	zassert_equal(ret, -EINVAL, "tee_invoke_fn failed with code %d", ret);

	t_call.smc_cb = fail_call;

	invoke_arg.func = 12;
	invoke_arg.session = 1;
	ret = tee_invoke_func(dev, &invoke_arg, 0, NULL);
	zassert_equal(ret, -EINVAL, "tee_invoke_fn failed with code %d", ret);

	t_call.smc_cb = fast_call;

	/* Happy pass */
	arg.uuid[0] = 111;
	arg.clnt_uuid[0] = 222;
	arg.clnt_login = TEEC_LOGIN_PUBLIC;
	param.attr = TEE_PARAM_ATTR_TYPE_NONE;
	param.a = 3333;
	ret = tee_open_session(dev, &arg, 1, &param, &session_id);
	zassert_ok(ret, "tee_open_session failed with code %d", ret);

	invoke_arg.func = 12;
	invoke_arg.session = 1;
	ret = tee_invoke_func(dev, &invoke_arg, 1, &param);
	zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);

	ret = tee_close_session(dev, session_id);
	zassert_ok(ret, "close_session failed with code %d", ret);
	t_call.pending = 0;
}

ZTEST(optee_test_suite, test_cancel)
{
	int ret;
	uint32_t session_id;
	struct tee_open_session_arg arg = {};
	struct tee_param param = {};
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = fast_call;

	arg.uuid[0] = 111;
	arg.clnt_uuid[0] = 222;
	arg.clnt_login = TEEC_LOGIN_PUBLIC;
	param.attr = TEE_PARAM_ATTR_TYPE_NONE;
	param.a = 3333;
	ret = tee_open_session(dev, &arg, 1, &param, &session_id);
	zassert_ok(ret, "tee_open_session failed with code %d", ret);

	ret = tee_cancel(dev, 1, 25);
	zassert_ok(ret, "tee_cancel failed with code %d", ret);

	ret = tee_close_session(dev, session_id);
	zassert_ok(ret, "close_session failed with code %d", ret);
	t_call.pending = 0;
}

void normal_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
		 unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
		 struct arm_smccc_res *res)
{
	t_call.a0 = a0;
	t_call.a1 = a1;
	t_call.a2 = a2;
	t_call.a3 = a3;
	t_call.a4 = a4;
	t_call.a5 = a5;
	t_call.a6 = a6;
	t_call.a7 = a7;

	switch (t_call.num) {
	case 0:
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_ALLOC;
		res->a1 = a4;
		res->a2 = a5;
		res->a3 = a3;
		res->a4 = 0;
		res->a5 = 0;
		break;
	case 1:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_FREE;
		/* The buffer cookie from the alloc reply */
		res->a1 = a4;
		res->a2 = a5;
		res->a3 = a3;
		res->a4 = a4;
		res->a5 = a5;
		break;
	case 2:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_FOREIGN_INTR;
		break;
	default:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
	}

	t_call.num++;
}

ZTEST(optee_test_suite, test_normal_calls)
{
	int ret;
	uint32_t session_id;
	struct tee_open_session_arg arg = {};
	struct tee_param param = {};
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = normal_call;

	arg.uuid[0] = 111;
	arg.clnt_uuid[0] = 222;
	arg.clnt_login = TEEC_LOGIN_PUBLIC;
	param.attr = TEE_PARAM_ATTR_TYPE_NONE;
	param.a = 3333;
	ret = tee_open_session(dev, &arg, 1, &param, &session_id);
	zassert_ok(ret, "tee_open_session failed with code %d", ret);

	t_call.num = 0;

	ret = tee_close_session(dev, session_id);
	zassert_ok(ret, "close_session failed with code %d", ret);
	t_call.pending = 0;
}

ZTEST(optee_test_suite, test_reg_unreg)
{
	int ret;
	int addr;
	struct tee_shm *shm = NULL;
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = normal_call;
	zassert_not_null(dev, "Unable to get dev");

	/* Fail pass */
	ret = tee_shm_register(dev, &addr, 1, 0, NULL);
	zassert_equal(ret, -EINVAL, "tee_shm_register failed with code %d", ret);
	t_call.num = 0;

	ret = tee_shm_register(dev, NULL, 1, 0, &shm);
	zassert_equal(ret, -ENOMEM, "tee_shm_register failed with code %d", ret);

	t_call.num = 0;
	ret = tee_shm_register(dev, &addr, 1, 0, NULL);
	zassert_equal(ret, -EINVAL, "tee_shm_register failed with code %d", ret);

	t_call.num = 0;
	ret = tee_shm_register(dev, &addr, 0, 0, &shm);
	zassert_equal(ret, 0, "tee_shm_register failed with code %d", ret);

	t_call.num = 0;
	ret = tee_shm_unregister(dev, NULL);
	zassert_equal(ret, -EINVAL, "tee_shm_unregister failed with code %d", ret);

	/* Happy pass */
	t_call.num = 0;
	ret = tee_shm_register(dev, &addr, 1, 0, &shm);
	zassert_ok(ret, "tee_shm_register failed with code %d", ret);

	t_call.num = 0;
	ret = tee_shm_unregister(dev, shm);
	zassert_ok(ret, "tee_shm_unregister failed with code %d", ret);

	t_call.num = 0;
	ret = tee_shm_alloc(dev, 1, 0, &shm);
	zassert_ok(ret, "tee_shm_alloc failed with code %d", ret);

	t_call.num = 0;
	ret = tee_shm_free(dev, shm);
	zassert_ok(ret, "tee_shm_free failed with code %d", ret);
	t_call.pending = 0;
}

static uint64_t regs_to_u64(uint32_t reg0, uint32_t reg1)
{
	return (uint64_t)(((uint64_t)reg0 << 32) | reg1);
}

/* Page addresses in one page list; its last entry points to the next list */
#define PL_ENTRIES    (OPTEE_MSG_NONCONTIG_PAGE_SIZE / sizeof(uint64_t) - 1)
/* Enough pages to need three page lists */
#define PL_TEST_PAGES (2 * PL_ENTRIES + 1)

static uint8_t pl_test_buf[PL_TEST_PAGES * OPTEE_MSG_NONCONTIG_PAGE_SIZE]
	__aligned(OPTEE_MSG_NONCONTIG_PAGE_SIZE);

static void page_list_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
			   unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
			   struct arm_smccc_res *res)
{
	struct optee_msg_arg *arg = (struct optee_msg_arg *)regs_to_u64(a1, a2);
	uint64_t *pl;

	res->a0 = OPTEE_SMC_RETURN_OK;

	if (arg->cmd != OPTEE_MSG_CMD_REGISTER_SHM) {
		return;
	}

	/* Walk the page lists as OP-TEE does */
	pl = (uint64_t *)(uintptr_t)(arg->params[0].u.tmem.buf_ptr &
				     ~(uint64_t)(OPTEE_MSG_NONCONTIG_PAGE_SIZE - 1));
	for (size_t i = 0; i < PL_TEST_PAGES; i++) {
		if (i > 0 && i % PL_ENTRIES == 0) {
			pl = (uint64_t *)(uintptr_t)pl[PL_ENTRIES];
		}
		zassert_equal(pl[i % PL_ENTRIES],
			      (uintptr_t)&pl_test_buf[i * OPTEE_MSG_NONCONTIG_PAGE_SIZE],
			      "Wrong address of page %zu", i);
	}

	t_call.num++;
}

ZTEST(optee_test_suite, test_reg_page_lists)
{
	int ret;
	struct tee_shm *shm;
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = page_list_call;

	ret = tee_shm_register(dev, pl_test_buf, sizeof(pl_test_buf), 0, &shm);
	zassert_ok(ret, "tee_shm_register failed with code %d", ret);
	zassert_equal(t_call.num, 1, "Page lists not checked");

	ret = tee_shm_unregister(dev, shm);
	zassert_ok(ret, "tee_shm_unregister failed with code %d", ret);

	t_call.pending = 0;
}

static void u64_to_regs(uint64_t val, unsigned long *reg0, unsigned long *reg1)
{
	*reg0 = val >> 32;
	*reg1 = val;
}

static void open_session_call(unsigned long a0, unsigned long a1, unsigned long a2,
			      unsigned long a3, unsigned long a4, unsigned long a5,
			      unsigned long a6, unsigned long a7, struct arm_smccc_res *res)
{
	struct optee_msg_arg *arg = (struct optee_msg_arg *)regs_to_u64(a1, a2);
	/* The caller's parameters follow the two meta parameters */
	struct optee_msg_param *p = arg->params + 2;
	const uint8_t ta_uuid[TEE_UUID_LEN] = { 111 };

	zassert_equal(arg->cmd, OPTEE_MSG_CMD_OPEN_SESSION, "Wrong cmd %u", arg->cmd);
	zassert_equal(arg->num_params, 6, "Wrong num_params %u", arg->num_params);

	zassert_equal(arg->params[0].attr, OPTEE_MSG_ATTR_TYPE_VALUE_INPUT | OPTEE_MSG_ATTR_META,
		      "Wrong TA UUID attr");
	zassert_mem_equal(&arg->params[0].u.value, ta_uuid, TEE_UUID_LEN, "Wrong TA UUID");
	zassert_equal(arg->params[1].attr, OPTEE_MSG_ATTR_TYPE_VALUE_INPUT | OPTEE_MSG_ATTR_META,
		      "Wrong client attr");
	zassert_equal(arg->params[1].u.value.c, TEEC_LOGIN_USER, "Wrong login");

	zassert_equal(p[0].attr, OPTEE_MSG_ATTR_TYPE_VALUE_INPUT, "Wrong attr 0");
	zassert_equal(p[0].u.value.a, 1, "Wrong input a");
	zassert_equal(p[0].u.value.b, 2, "Wrong input b");
	zassert_equal(p[0].u.value.c, 3, "Wrong input c");

	zassert_equal(p[1].attr, OPTEE_MSG_ATTR_TYPE_VALUE_OUTPUT, "Wrong attr 1");
	p[1].u.value.a = 5555;
	p[1].u.value.b = 6666;
	p[1].u.value.c = 7777;

	zassert_equal(p[2].attr, OPTEE_MSG_ATTR_TYPE_VALUE_INOUT, "Wrong attr 2");
	zassert_equal(p[2].u.value.a, 3333, "Wrong inout a");
	p[2].u.value.a = 4444;

	zassert_equal(p[3].attr, OPTEE_MSG_ATTR_TYPE_RMEM_INOUT, "Wrong attr 3");
	zassert_equal(p[3].u.rmem.offs, 16, "Wrong memref offset");
	zassert_equal(p[3].u.rmem.size, 64, "Wrong memref size");
	zassert_equal(p[3].u.rmem.shm_ref, 0x1000, "Wrong memref shm_ref");
	/* The TA used only part of the buffer */
	p[3].u.rmem.size = 8;

	arg->ret = TEEC_SUCCESS;
	arg->ret_origin = TEEC_ORIGIN_TRUSTED_APP;
	arg->session = 7;
	res->a0 = OPTEE_SMC_RETURN_OK;
}

ZTEST(optee_test_suite, test_open_session_params)
{
	int ret;
	uint32_t session_id;
	struct tee_open_session_arg arg = {};
	struct tee_param param[4] = {
		{ .attr = TEE_PARAM_ATTR_TYPE_VALUE_INPUT, .a = 1, .b = 2, .c = 3 },
		{ .attr = TEE_PARAM_ATTR_TYPE_VALUE_OUTPUT },
		{ .attr = TEE_PARAM_ATTR_TYPE_VALUE_INOUT, .a = 3333 },
		/* a = offset, b = size, c = shared memory reference */
		{ .attr = TEE_PARAM_ATTR_TYPE_MEMREF_INOUT, .a = 16, .b = 64, .c = 0x1000 },
	};
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = open_session_call;

	arg.uuid[0] = 111;
	arg.clnt_login = TEEC_LOGIN_USER;
	ret = tee_open_session(dev, &arg, ARRAY_SIZE(param), param, &session_id);
	zassert_ok(ret, "tee_open_session failed with code %d", ret);
	zassert_equal(session_id, 7, "Wrong session %u", session_id);
	zassert_equal(arg.ret, TEEC_SUCCESS, "Wrong ret %u", arg.ret);
	zassert_equal(arg.ret_origin, TEEC_ORIGIN_TRUSTED_APP, "Wrong origin %u",
		      arg.ret_origin);

	zassert_equal(param[0].attr, TEE_PARAM_ATTR_TYPE_VALUE_INPUT, "Wrong attr 0");
	zassert_equal(param[0].a, 1, "Input a changed");
	zassert_equal(param[0].b, 2, "Input b changed");
	zassert_equal(param[0].c, 3, "Input c changed");

	zassert_equal(param[1].attr, TEE_PARAM_ATTR_TYPE_VALUE_OUTPUT, "Wrong attr 1");
	zassert_equal(param[1].a, 5555, "Wrong output a");
	zassert_equal(param[1].b, 6666, "Wrong output b");
	zassert_equal(param[1].c, 7777, "Wrong output c");

	zassert_equal(param[2].attr, TEE_PARAM_ATTR_TYPE_VALUE_INOUT, "Wrong attr 2");
	zassert_equal(param[2].a, 4444, "Wrong inout a");

	zassert_equal(param[3].attr, TEE_PARAM_ATTR_TYPE_MEMREF_INOUT, "Wrong attr 3");
	zassert_equal(param[3].a, 16, "Wrong memref offset");
	zassert_equal(param[3].b, 8, "Wrong memref size");
	zassert_equal(param[3].c, 0x1000, "Wrong memref shm_ref");

	t_call.smc_cb = fast_call;
	ret = tee_close_session(dev, session_id);
	zassert_ok(ret, "close_session failed with code %d", ret);
	t_call.pending = 0;
}

static void open_session_bad_param_call(unsigned long a0, unsigned long a1, unsigned long a2,
					unsigned long a3, unsigned long a4, unsigned long a5,
					unsigned long a6, unsigned long a7,
					struct arm_smccc_res *res)
{
	struct optee_msg_arg *arg = (struct optee_msg_arg *)regs_to_u64(a1, a2);

	if (arg->cmd == OPTEE_MSG_CMD_CLOSE_SESSION) {
		zassert_equal(arg->session, 7, "Wrong session %u", arg->session);
		t_call.num++;
	} else {
		zassert_equal(arg->cmd, OPTEE_MSG_CMD_OPEN_SESSION, "Wrong cmd %u", arg->cmd);
		/* Not a parameter type */
		arg->params[2].attr = OPTEE_MSG_ATTR_TYPE_MASK;
		arg->ret = TEEC_SUCCESS;
		arg->session = 7;
	}

	res->a0 = OPTEE_SMC_RETURN_OK;
}

ZTEST(optee_test_suite, test_open_session_bad_param)
{
	int ret;
	uint32_t session_id;
	struct tee_open_session_arg arg = {};
	struct tee_param param = { .attr = TEE_PARAM_ATTR_TYPE_VALUE_OUTPUT };
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = open_session_bad_param_call;

	ret = tee_open_session(dev, &arg, 1, &param, &session_id);
	zassert_equal(ret, -EINVAL, "Wrong return %d", ret);
	zassert_equal(arg.ret, TEEC_ERROR_COMMUNICATION, "Wrong ret %u", arg.ret);
	zassert_equal(arg.ret_origin, TEEC_ORIGIN_COMMS, "Wrong origin %u", arg.ret_origin);
	zassert_equal(t_call.num, 1, "Session closed %d times", t_call.num);
	t_call.pending = 0;
}

uint64_t g_shm_ref;
uint64_t g_func_shm_ref;

void cmd_alloc_free_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
			 unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
			 struct arm_smccc_res *res)
{
	struct optee_msg_arg *arg;
	struct tee_shm *shm;

	t_call.a0 = a0;
	t_call.a1 = a1;
	t_call.a2 = a2;
	t_call.a3 = a3;
	t_call.a4 = a4;
	t_call.a5 = a5;
	t_call.a6 = a6;
	t_call.a7 = a7;

	res->a1 = a1;
	res->a2 = a2;
	res->a3 = a3;
	res->a4 = a4;
	res->a5 = a5;

	switch (t_call.num) {
	case 0:
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_ALLOC;
		res->a1 = OPTEE_MSG_GET_ARG_SIZE(1); /* size */
		break;
	case 1:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_CMD;
		arg = (struct optee_msg_arg *)regs_to_u64(a1, a2);
		arg->cmd = OPTEE_RPC_CMD_SHM_ALLOC;
		arg->num_params = 1;
		arg->params[0].attr = OPTEE_MSG_ATTR_TYPE_VALUE_INPUT;
		arg->params[0].u.value.b = 4096;
		arg->params[0].u.value.a = OPTEE_RPC_SHM_TYPE_KERNEL;
		res->a1 = a4;
		res->a2 = a5;
		g_shm_ref = regs_to_u64(a4, a5);
		break;
	case 2:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_CMD;
		printk("a1 %lx, a2 %lx a4 %lx a5 %lx\n", a1, a2);
		shm = (struct tee_shm *)regs_to_u64(a1, a2);
		zassert_true(shm->size >= OPTEE_MSG_GET_ARG_SIZE(1), "shm size too small");
		arg = (struct optee_msg_arg *)shm->addr;
		arg->cmd = OPTEE_RPC_CMD_SHM_FREE;
		arg->num_params = 1;
		arg->params[0].attr = OPTEE_MSG_ATTR_TYPE_VALUE_INPUT;
		arg->params[0].u.value.a = OPTEE_RPC_SHM_TYPE_KERNEL;
		arg->params[0].u.value.b = g_func_shm_ref;
		u64_to_regs(g_shm_ref, &res->a1, &res->a2);
		break;
	case 3:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		u64_to_regs(g_shm_ref, &res->a1, &res->a2);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_FREE;
		break;
	case 4:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
		break;
	default:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
	}

	t_call.num++;
}

ZTEST(optee_test_suite, test_func_shm_alloc)
{
	int ret;
	uint32_t session_id;
	struct tee_open_session_arg arg = {};
	struct tee_invoke_func_arg invoke_arg = {};
	struct tee_param param = {};
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = fast_call;

	arg.uuid[0] = 111;
	arg.clnt_uuid[0] = 222;
	arg.clnt_login = TEEC_LOGIN_PUBLIC;
	param.attr = TEE_PARAM_ATTR_TYPE_NONE;
	param.a = 3333;
	ret = tee_open_session(dev, &arg, 1, &param, &session_id);
	zassert_ok(ret, "tee_open_session failed with code %d", ret);

	t_call.num = 0;
	t_call.smc_cb = cmd_alloc_free_call;

	invoke_arg.func = 12;
	invoke_arg.session = 1;
	ret = tee_invoke_func(dev, &invoke_arg, 1, &param);
	zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);

	t_call.num = 0;
	t_call.smc_cb = fast_call;

	ret = tee_close_session(dev, session_id);
	zassert_ok(ret, "close_session failed with code %d", ret);

	t_call.pending = 0;
}

K_KERNEL_STACK_DEFINE(supp_stack, 8192);
#define TEE_NUM_PARAMS 5
static struct k_thread supp_thread_data;
volatile int supp_thread_ok;

void cmd_rpc_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
		  unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
		  struct arm_smccc_res *res)
{
	struct optee_msg_arg *arg;
	struct tee_shm *shm;

	t_call.a0 = a0;
	t_call.a1 = a1;
	t_call.a2 = a2;
	t_call.a3 = a3;
	t_call.a4 = a4;
	t_call.a5 = a5;
	t_call.a6 = a6;
	t_call.a7 = a7;

	res->a1 = a1;
	res->a2 = a2;
	res->a3 = a3;
	res->a4 = a4;
	res->a5 = a5;

	switch (t_call.num) {
	case 0:
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_ALLOC;
		res->a1 = OPTEE_MSG_GET_ARG_SIZE(2); /* size */
		break;
	case 1:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_CMD;
		arg = (struct optee_msg_arg *)regs_to_u64(a1, a2);
		/* Fall back to supplicant branch */
		arg->cmd = 555;
		arg->num_params = 2;
		arg->params[0].attr = OPTEE_MSG_ATTR_TYPE_VALUE_INPUT;
		arg->params[0].u.value.a = 1111;
		arg->params[0].u.value.b = 3;
		arg->params[1].attr = OPTEE_MSG_ATTR_TYPE_VALUE_OUTPUT;
		res->a1 = a4;
		res->a2 = a5;
		break;
	case 2:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		shm = (struct tee_shm *)regs_to_u64(a1, a2);
		arg = (struct optee_msg_arg *)shm->addr;
		zassert_true(shm->size >= OPTEE_MSG_GET_ARG_SIZE(2), "shm size too small");
		zassert_equal(arg->params[1].attr, OPTEE_MSG_ATTR_TYPE_VALUE_OUTPUT,
			      "%s failed wrong attr %lx", __func__, arg->params[0].attr);
		zassert_equal(arg->params[1].u.value.a, 0x1234, "%s failed wrong a %lx",
			      __func__, arg->params[0].u.value.a);
		zassert_equal(arg->params[1].u.value.b, 0x5678, "%s failed wrong b %lx",
			      __func__, arg->params[0].u.value.b);
		res->a0 = OPTEE_SMC_RETURN_OK;
		break;
	default:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
	}

	t_call.num++;
}

static uint32_t no_supp_cmd;

void cmd_rpc_no_supp_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
			  unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
			  struct arm_smccc_res *res)
{
	struct optee_msg_arg *arg;
	struct tee_shm *shm;

	res->a1 = a1;
	res->a2 = a2;
	res->a3 = a3;
	res->a4 = a4;
	res->a5 = a5;

	switch (t_call.num) {
	case 0:
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_ALLOC;
		res->a1 = OPTEE_MSG_GET_ARG_SIZE(1); /* size */
		break;
	case 1:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_CMD;
		arg = (struct optee_msg_arg *)regs_to_u64(a1, a2);
		arg->cmd = no_supp_cmd;
		arg->num_params = 1;
		arg->params[0].attr = OPTEE_MSG_ATTR_TYPE_VALUE_INPUT;
		arg->params[0].u.value.a = OPTEE_RPC_SHM_TYPE_APPL;
		arg->params[0].u.value.b = 4096;
		res->a1 = a4;
		res->a2 = a5;
		break;
	case 2:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		shm = (struct tee_shm *)regs_to_u64(a1, a2);
		arg = (struct optee_msg_arg *)shm->addr;
		zassert_equal(arg->ret, TEEC_ERROR_COMMUNICATION,
			      "RPC %u with no supplicant returned %x", no_supp_cmd, arg->ret);
		res->a0 = OPTEE_SMC_RETURN_OK;
		break;
	default:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
	}

	t_call.num++;
}

ZTEST(optee_test_suite, test_func_rpc_no_supp_returns_comm_error)
{
	int ret;
	struct tee_invoke_func_arg invoke_arg = {};
	struct tee_param param = {};
	unsigned int num_params = 1;
	uint32_t func;
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);
	const uint32_t cmds[] = { 555, OPTEE_RPC_CMD_SHM_ALLOC };

	Z_TEST_SKIP_IFDEF(CONFIG_OPTEE_SUPPLICANT);
	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.smc_cb = cmd_rpc_no_supp_call;
	invoke_arg.func = 12;
	invoke_arg.session = 1;

	ARRAY_FOR_EACH(cmds, i) {
		no_supp_cmd = cmds[i];
		t_call.num = 0;
		ret = tee_invoke_func(dev, &invoke_arg, 1, &param);
		zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);
		zassert_equal(t_call.num, 3, "RPC %u did not complete", no_supp_cmd);
	}

	ret = tee_suppl_recv(dev, &func, &num_params, &param);
	zassert_equal(ret, -ENOSYS, "tee_suppl_recv returned %d", ret);
	ret = tee_suppl_send(dev, 0, num_params, &param);
	zassert_equal(ret, -ENOSYS, "tee_suppl_send returned %d", ret);

	t_call.pending = 0;
}

static void supp_thread_comm(void)
{
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);
	struct tee_param params[TEE_NUM_PARAMS];
	unsigned int num_params = TEE_NUM_PARAMS;
	uint32_t func;
	int ret;

	supp_thread_ok = true;

	ret = tee_suppl_recv(dev, &func, &num_params, params);

	if (ret != 0) {
		printk("tee_suppl_recv failed with %d\n", ret);
		supp_thread_ok = false;
	}

	if (func != 555 || num_params != 2) {
		printk("Unexpected func & num_params %d %d\n", func, num_params);
		supp_thread_ok = false;
	}

	if (params[0].attr != OPTEE_MSG_ATTR_TYPE_VALUE_INPUT ||
	    params[1].attr != OPTEE_MSG_ATTR_TYPE_VALUE_OUTPUT ||
	    params[0].a != 1111 ||
	    params[0].b != 3) {
		printk("Unexpected params %d %d %d\n", params[0].attr,
		       params[0].a, params[0].b);
		supp_thread_ok = false;
	}

	params[1].a = 0x1234;
	params[1].b = 0x5678;
	tee_suppl_send(dev, 0, 2, params);
}

ZTEST(optee_test_suite, test_func_rpc_supp_cmd)
{
	int ret;
	uint32_t session_id;
	struct tee_open_session_arg arg = {};
	struct tee_invoke_func_arg invoke_arg = {};
	struct tee_param param = {};
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);
	k_tid_t tid;

	Z_TEST_SKIP_IFNDEF(CONFIG_OPTEE_SUPPLICANT);

	tid = k_thread_create(&supp_thread_data, supp_stack,
			      K_KERNEL_STACK_SIZEOF(supp_stack),
			      (k_thread_entry_t)supp_thread_comm, NULL, NULL, NULL,
			      K_PRIO_PREEMPT(CONFIG_NUM_PREEMPT_PRIORITIES - 1), 0, K_NO_WAIT);
	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = fast_call;

	arg.uuid[0] = 111;
	arg.clnt_uuid[0] = 222;
	arg.clnt_login = TEEC_LOGIN_PUBLIC;
	param.attr = TEE_PARAM_ATTR_TYPE_NONE;
	param.a = 3333;
	ret = tee_open_session(dev, &arg, 1, &param, &session_id);
	zassert_ok(ret, "tee_open_session failed with code %d", ret);

	t_call.num = 0;
	t_call.smc_cb = cmd_rpc_call;

	invoke_arg.func = 12;
	invoke_arg.session = 1;
	ret = tee_invoke_func(dev, &invoke_arg, 1, &param);
	zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);

	t_call.num = 0;
	t_call.smc_cb = fast_call;

	ret = tee_close_session(dev, session_id);
	zassert_ok(ret, "close_session failed with code %d", ret);
	zassert_true(supp_thread_ok, "supp_thread_comm failed");
	t_call.pending = 0;
	k_thread_abort(tid);
}

void cmd_shm_alloc_appl(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
			unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
			struct arm_smccc_res *res)
{
	struct optee_msg_arg *arg;
	struct tee_shm *shm;

	t_call.a0 = a0;
	t_call.a1 = a1;
	t_call.a2 = a2;
	t_call.a3 = a3;
	t_call.a4 = a4;
	t_call.a5 = a5;
	t_call.a6 = a6;
	t_call.a7 = a7;

	res->a1 = a1;
	res->a2 = a2;
	res->a3 = a3;
	res->a4 = a4;
	res->a5 = a5;

	switch (t_call.num) {
	case 0:
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_ALLOC;
		res->a1 = OPTEE_MSG_GET_ARG_SIZE(1); /* size */
		break;
	case 1:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_CMD;
		arg = (struct optee_msg_arg *)regs_to_u64(a1, a2);
		arg->cmd = OPTEE_RPC_CMD_SHM_ALLOC;
		arg->num_params = 1;
		arg->params[0].attr = OPTEE_MSG_ATTR_TYPE_VALUE_INPUT;
		arg->params[0].u.value.b = 4096;
		arg->params[0].u.value.a = OPTEE_RPC_SHM_TYPE_APPL;
		res->a1 = a4;
		res->a2 = a5;
		g_shm_ref = regs_to_u64(a4, a5);
		break;
	case 2:
		res->a0 = OPTEE_SMC_RETURN_OK;
		break;
	case 3:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_CMD;
		shm = (struct tee_shm *)regs_to_u64(a1, a2);
		arg = (struct optee_msg_arg *)shm->addr;
		zassert_true(shm->size >= OPTEE_MSG_GET_ARG_SIZE(1), "shm size too small");
		arg->cmd = OPTEE_RPC_CMD_SHM_FREE;
		arg->num_params = 1;
		arg->params[0].attr = OPTEE_MSG_ATTR_TYPE_VALUE_INPUT;
		arg->params[0].u.value.a = OPTEE_RPC_SHM_TYPE_APPL;
		arg->params[0].u.value.b = g_shm_ref;
		u64_to_regs(g_shm_ref, &res->a1, &res->a2);
		break;
	case 4:
		u64_to_regs(g_shm_ref, &res->a1, &res->a2);
		res->a0 = OPTEE_SMC_RETURN_OK;
		break;
	case 5:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
		break;
	default:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
	}

	t_call.num++;
}

static void supp_thread_alloc(void)
{
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);
	struct tee_param params[TEE_NUM_PARAMS];
	void *mem;
	unsigned int num_params = TEE_NUM_PARAMS;
	uint32_t func;
	int ret;

	supp_thread_ok = true;

	ret = tee_suppl_recv(dev, &func, &num_params, params);

	if (ret != 0) {
		printk("tee_suppl_recv failed with %d\n", ret);
		supp_thread_ok = false;
		goto fail1;
	}

	if (func != OPTEE_RPC_CMD_SHM_ALLOC || num_params != 1) {
		printk("Unexpected func & num_params %d %d\n", func, num_params);
		supp_thread_ok = false;
		goto fail1;
	}

	if (params[0].attr != OPTEE_MSG_ATTR_TYPE_VALUE_INOUT ||
	    params[0].a != OPTEE_RPC_SHM_TYPE_APPL) {
		printk("Unexpected params %d %d\n", params[0].attr,
		       params[0].a);
		supp_thread_ok = false;
		goto fail1;
	}

	mem = k_malloc(params[0].b);

	if (!mem) {
		printk("k_malloc failed\n");
		supp_thread_ok = false;
		goto fail1;
	}

	params[0].c = (uint64_t)mem;
	tee_suppl_send(dev, 0, 1, params);

	ret = tee_suppl_recv(dev, &func, &num_params, params);
	if (func != OPTEE_RPC_CMD_SHM_FREE || num_params != 1) {
		printk("Unexpected func & num_params %d %d\n", func, num_params);
		supp_thread_ok = false;
		goto fail2;
	}

	tee_suppl_send(dev, 0, 1, params);
	k_free(mem);

	return;
fail1:
	tee_suppl_send(dev, -1, 1, params);
fail2:
	tee_suppl_send(dev, -1, 1, params);
}

ZTEST(optee_test_suite, test_func_rpc_shm_alloc_appl)
{
	int ret;
	uint32_t session_id;
	struct tee_open_session_arg arg = {};
	struct tee_invoke_func_arg invoke_arg = {};
	struct tee_param param = {};
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);
	k_tid_t tid;

	Z_TEST_SKIP_IFNDEF(CONFIG_OPTEE_SUPPLICANT);

	tid = k_thread_create(&supp_thread_data, supp_stack,
			      K_KERNEL_STACK_SIZEOF(supp_stack),
			      (k_thread_entry_t)supp_thread_alloc, NULL, NULL, NULL,
			      K_PRIO_PREEMPT(CONFIG_NUM_PREEMPT_PRIORITIES - 1), 0, K_NO_WAIT);
	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = fast_call;

	arg.uuid[0] = 111;
	arg.clnt_uuid[0] = 222;
	arg.clnt_login = TEEC_LOGIN_PUBLIC;
	param.attr = TEE_PARAM_ATTR_TYPE_NONE;
	param.a = 3333;
	ret = tee_open_session(dev, &arg, 1, &param, &session_id);
	zassert_ok(ret, "tee_open_session failed with code %d", ret);

	t_call.num = 0;
	t_call.smc_cb = cmd_shm_alloc_appl;

	invoke_arg.func = 12;
	invoke_arg.session = 1;
	ret = tee_invoke_func(dev, &invoke_arg, 1, &param);
	zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);
	zassert_true(supp_thread_ok, "supp_thread failed");

	t_call.num = 0;
	t_call.smc_cb = fast_call;

	ret = tee_close_session(dev, session_id);
	zassert_ok(ret, "close_session failed with code %d", ret);
	t_call.pending = 0;
	k_thread_abort(tid);
}

void cmd_gettime_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
		      unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
		      struct arm_smccc_res *res)
{
	struct optee_msg_arg *arg;
	struct tee_shm *shm;

	res->a1 = a1;
	res->a2 = a2;
	res->a3 = a3;
	res->a4 = a4;
	res->a5 = a5;

	switch (t_call.num) {
	case 0:
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_ALLOC;
		res->a1 = OPTEE_MSG_GET_ARG_SIZE(1); /* size */
		break;
	case 1:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_CMD;
		arg = (struct optee_msg_arg *)regs_to_u64(a1, a2);
		arg->cmd = OPTEE_RPC_CMD_GET_TIME;
		arg->num_params = 1;
		arg->params[0].attr = OPTEE_MSG_ATTR_TYPE_VALUE_OUTPUT;
		res->a1 = a4;
		res->a2 = a5;
		g_shm_ref = regs_to_u64(a4, a5);
		break;
	case 2:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_FREE;
		shm = (struct tee_shm *)regs_to_u64(a1, a2);
		arg = (struct optee_msg_arg *)shm->addr;
		zassert_true(shm->size >= OPTEE_MSG_GET_ARG_SIZE(1), "shm size too small");

		t_call.a6 = arg->params[0].u.value.a;
		t_call.a7 = arg->params[0].u.value.b;
		u64_to_regs(g_shm_ref, &res->a1, &res->a2);
		break;
	case 3:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
		break;
	default:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
	}

	t_call.num++;
}

ZTEST(optee_test_suite, test_gettime)
{
	int ret;
	uint32_t session_id;
	uint64_t before, after, reported;
	struct tee_open_session_arg arg = {};
	struct tee_invoke_func_arg invoke_arg = {};
	struct tee_param param = {};
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = fast_call;

	arg.uuid[0] = 111;
	arg.clnt_uuid[0] = 222;
	arg.clnt_login = TEEC_LOGIN_PUBLIC;
	param.attr = TEE_PARAM_ATTR_TYPE_NONE;
	param.a = 3333;
	ret = tee_open_session(dev, &arg, 1, &param, &session_id);
	zassert_ok(ret, "tee_open_session failed with code %d", ret);

	t_call.num = 0;
	t_call.smc_cb = cmd_gettime_call;

	invoke_arg.func = 12;
	invoke_arg.session = 1;
	before = (uint64_t)k_uptime_ticks();
	ret = tee_invoke_func(dev, &invoke_arg, 1, &param);
	after = (uint64_t)k_uptime_ticks();
	zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);

	/* The driver reports the uptime it read while serving the request */
	zassert_true(t_call.a6 > 0U, "Uptime is below one second");
	zassert_true(t_call.a7 < NSEC_PER_SEC, "Unexpected nsecs");
	reported = k_sec_to_ticks_floor64(t_call.a6) + k_ns_to_ticks_ceil64(t_call.a7);
	zassert_between_inclusive(reported, before, after, "Unexpected time");

	t_call.num = 0;
	t_call.smc_cb = fast_call;

	ret = tee_close_session(dev, session_id);
	zassert_ok(ret, "close_session failed with code %d", ret);
	t_call.pending = 0;
}

void cmd_suspend_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
		      unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
		      struct arm_smccc_res *res)
{
	struct optee_msg_arg *arg;
	struct tee_shm *shm;

	res->a1 = a1;
	res->a2 = a2;
	res->a3 = a3;
	res->a4 = a4;
	res->a5 = a5;

	switch (t_call.num) {
	case 0:
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_ALLOC;
		res->a1 = OPTEE_MSG_GET_ARG_SIZE(1); /* size */
		break;
	case 1:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_CMD;
		arg = (struct optee_msg_arg *)regs_to_u64(a1, a2);
		arg->cmd = OPTEE_RPC_CMD_SUSPEND;
		arg->num_params = 1;
		arg->params[0].attr = OPTEE_MSG_ATTR_TYPE_VALUE_INPUT;
		arg->params[0].u.value.a = t_call.a0;
		res->a1 = a4;
		res->a2 = a5;
		g_shm_ref = regs_to_u64(a4, a5);
		break;
	case 2:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_FREE;
		shm = (struct tee_shm *)regs_to_u64(a1, a2);
		zassert_true(shm->size >= OPTEE_MSG_GET_ARG_SIZE(1), "shm size too small");
		arg = (struct optee_msg_arg *)shm->addr;

		t_call.a6 = arg->params[0].u.value.a;
		t_call.a7 = arg->params[0].u.value.b;
		u64_to_regs(g_shm_ref, &res->a1, &res->a2);
		break;
	case 3:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
		break;
	default:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
	}

	t_call.num++;
}

ZTEST(optee_test_suite, test_suspend)
{
	int ret;
	uint32_t session_id;
	struct tee_open_session_arg arg = {};
	struct tee_invoke_func_arg invoke_arg = {};
	struct tee_param param = {};
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = fast_call;

	arg.uuid[0] = 111;
	arg.clnt_uuid[0] = 222;
	arg.clnt_login = TEEC_LOGIN_PUBLIC;
	param.attr = TEE_PARAM_ATTR_TYPE_NONE;
	param.a = 3333;
	ret = tee_open_session(dev, &arg, 1, &param, &session_id);
	zassert_ok(ret, "tee_open_session failed with code %d", ret);

	t_call.num = 0;
	t_call.a0 = 4000; /* Set timeout 4000 ms */
	t_call.smc_cb = cmd_suspend_call;

	invoke_arg.func = 12;
	invoke_arg.session = 1;
	ret = tee_invoke_func(dev, &invoke_arg, 1, &param);
	zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);

	t_call.num = 0;
	t_call.smc_cb = fast_call;

	ret = tee_close_session(dev, session_id);
	zassert_ok(ret, "close_session failed with code %d", ret);
	t_call.pending = 0;
}

void cmd_notify_alloc_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
			   unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
			   struct arm_smccc_res *res)
{
	res->a1 = a1;
	res->a2 = a2;
	res->a3 = a3;
	res->a4 = a4;
	res->a5 = a5;

	switch (t_call.num) {
	case 0:
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_ALLOC;
		res->a1 = OPTEE_MSG_GET_ARG_SIZE(1); /* size */
		break;
	case 1:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
		/* res->a1 = a4; */
		/* res->a2 = a5; */
		g_shm_ref = regs_to_u64(a4, a5);
		break;
	default:
		zassert_equal(a0, 0x32000004, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
	}

	t_call.num++;
}

void cmd_notify_free_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
			  unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
			  struct arm_smccc_res *res)
{
	res->a1 = a1;
	res->a2 = a2;
	res->a3 = a3;
	res->a4 = a4;
	res->a5 = a5;

	switch (t_call.num) {
	case 0:
		zassert_equal(a0, 0x32000004, "%s failed with ret %lx", __func__, a0);
		u64_to_regs(g_shm_ref, &res->a1, &res->a2);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_FREE;
		break;
	case 1:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
		res->a1 = a4;
		res->a2 = a5;
		break;
	default:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
	}

	t_call.num++;
}

static struct test_call wait_call;
static struct test_call send_call;

void cmd_notify_wait_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
			  unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
			  struct arm_smccc_res *res)
{
	struct optee_msg_arg *arg;
	struct tee_shm *shm;

	res->a1 = a1;
	res->a2 = a2;
	res->a3 = a3;
	res->a4 = a4;
	res->a5 = a5;

	switch (wait_call.num) {
	case 0:
		zassert_equal(a0, 0x32000004, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_CMD;
		shm = (struct tee_shm *)g_shm_ref;
		arg = (struct optee_msg_arg *)shm->addr;
		zassert_true(shm->size >= OPTEE_MSG_GET_ARG_SIZE(1), "shm size too small");
		arg->cmd = OPTEE_RPC_CMD_NOTIFICATION;
		arg->num_params = 1;
		arg->params[0].attr = OPTEE_MSG_ATTR_TYPE_VALUE_INPUT;
		arg->params[0].u.value.a = OPTEE_RPC_NOTIFICATION_WAIT;
		arg->params[0].u.value.b = wait_call.a0; /* Set notification key */
		u64_to_regs(g_shm_ref, &res->a1, &res->a2);
		break;
	default:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
		wait_call.a6 = 1;
	}

	wait_call.num++;
}

void cmd_notify_send_call(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
			  unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
			  struct arm_smccc_res *res)
{
	struct optee_msg_arg *arg;
	struct tee_shm *shm;

	res->a1 = a1;
	res->a2 = a2;
	res->a3 = a3;
	res->a4 = a4;
	res->a5 = a5;

	switch (send_call.num) {
	case 0:
		zassert_equal(a0, 0x32000004, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_RPC_PREFIX | OPTEE_SMC_RPC_FUNC_CMD;
		shm = (struct tee_shm *)g_shm_ref;
		arg = (struct optee_msg_arg *)shm->addr;
		zassert_true(shm->size >= OPTEE_MSG_GET_ARG_SIZE(1), "shm size too small");
		arg->cmd = OPTEE_RPC_CMD_NOTIFICATION;
		arg->num_params = 1;
		arg->params[0].attr = OPTEE_MSG_ATTR_TYPE_VALUE_INPUT;
		arg->params[0].u.value.a = OPTEE_RPC_NOTIFICATION_SEND;
		arg->params[0].u.value.b = send_call.a0; /* Set notification key */
		u64_to_regs(g_shm_ref, &res->a1, &res->a2);
		break;
	default:
		zassert_equal(a0, 0x32000003, "%s failed with ret %lx", __func__, a0);
		res->a0 = OPTEE_SMC_RETURN_OK;
		send_call.a6 = 1;
	}

	send_call.num++;
}

static int test_invoke_fn(const struct device *const dev, uint32_t session_id)
{
	struct tee_invoke_func_arg invoke_arg = {};
	struct tee_param param = {};

	invoke_arg.func = 12;
	invoke_arg.session = session_id;

	return tee_invoke_func(dev, &invoke_arg, 1, &param);
}

static void wait_handler(void *arg0, void *arg1, void *arg2)
{
	int ret;
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	ARG_UNUSED(arg0);
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);

	/* This expects wait_call.a0 to be set as key and wait_call.a4 as session_id */
	wait_call.pending = 1;
	wait_call.th_id = k_current_get();
	wait_call.num = 0;
	wait_call.a6 = 0; /* result */

	wait_call.smc_cb = cmd_notify_wait_call;

	ret = test_invoke_fn(dev, t_call.a4);
	zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);
	wait_call.a6 = 1;
	wait_call.pending = 0;
}

#define WAIT_STACKSIZE 512
#define WAIT_PRIORITY  4

static K_THREAD_STACK_DEFINE(wait_stack, WAIT_STACKSIZE);
static struct k_thread wait_thread;

static void do_wait(int key, uint32_t session_id)
{
	wait_call.a0 = key;
	wait_call.a4 = session_id;
	k_thread_create(&wait_thread, wait_stack, WAIT_STACKSIZE, wait_handler,
			INT_TO_POINTER(1) /* key */,
			NULL, NULL, K_PRIO_COOP(WAIT_PRIORITY), 0, K_NO_WAIT);
}

ZTEST(optee_test_suite, test_notify)
{
	int ret;
	uint32_t session_id;
	struct tee_open_session_arg arg = {};
	struct tee_param param = {};
	const struct device *const dev = DEVICE_DT_GET_ONE(linaro_optee_tz);

	zassert_not_null(dev, "Unable to get dev");

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = fast_call;

	arg.uuid[0] = 111;
	arg.clnt_uuid[0] = 222;
	arg.clnt_login = TEEC_LOGIN_PUBLIC;
	param.attr = TEE_PARAM_ATTR_TYPE_NONE;
	param.a = 3333;
	ret = tee_open_session(dev, &arg, 1, &param, &session_id);
	zassert_ok(ret, "tee_open_session failed with code %d", ret);

	t_call.num = 0;
	t_call.smc_cb = cmd_notify_alloc_call;

	ret = test_invoke_fn(dev, session_id);
	zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);
	t_call.pending = 0;

	/* Wait then send */
	do_wait(1, session_id);
	k_sleep(K_MSEC(100));

	send_call.pending = 1;
	send_call.num = 0;
	send_call.a0 = 1; /* key */
	send_call.smc_cb = cmd_notify_send_call;

	ret = test_invoke_fn(dev, session_id);
	zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);
	send_call.pending = 0;

	k_sleep(K_MSEC(100));
	zassert_equal(wait_call.a6, 1, "Notify wait is still in progress");

	/* Test send then wait */
	send_call.pending = 1;
	send_call.num = 0;
	send_call.a0 = 2; /* key */
	send_call.smc_cb = cmd_notify_send_call;

	ret = test_invoke_fn(dev, session_id);
	zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);
	send_call.pending = 0;

	wait_call.pending = 1;
	wait_call.th_id = k_current_get();
	wait_call.num = 0;
	wait_call.a0 = 2; /* key */

	wait_call.smc_cb = cmd_notify_wait_call;

	ret = test_invoke_fn(dev, session_id);
	zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);

	wait_call.pending = 0;
	/* End of test section */

	t_call.pending = 1;
	t_call.num = 0;
	t_call.smc_cb = cmd_notify_free_call;

	ret = test_invoke_fn(dev, session_id);
	zassert_ok(ret, "tee_invoke_fn failed with code %d", ret);

	t_call.num = 0;
	t_call.smc_cb = fast_call;

	ret = tee_close_session(dev, session_id);
	zassert_ok(ret, "close_session failed with code %d", ret);
	t_call.pending = 0;
}

ZTEST_SUITE(optee_test_suite, NULL, NULL, NULL, NULL, NULL);
