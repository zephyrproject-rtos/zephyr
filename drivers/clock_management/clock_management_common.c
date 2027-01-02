/*
 * Copyright 2024 NXP
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/clock_management.h>
#include <zephyr/drivers/clock_management/clock_helpers.h>
#include <stdlib.h>
#include <zephyr/logging/log.h>
#include "clock_management_common.h"
LOG_MODULE_REGISTER(clock_management, CONFIG_CLOCK_MANAGEMENT_LOG_LEVEL);

/*
 * If runtime clocking is disabled, we have no need to store clock output
 * structures for every consumer, so consumers simply get a pointer to the
 * underlying clock object. This macro handles the difference in accessing
 * the clock based on if runtime clocking is enabled or not.
 */
#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
#define GET_CLK_CORE(_clk) ((_clk)->clk_core)
#else
#define GET_CLK_CORE(_clk) ((const struct clk *)_clk)
#endif

#ifdef CONFIG_LOG
/* We log with a lock held. Use a mutex in this case instead. */
K_MUTEX_DEFINE(clock_mgmt_mutex);
#else
k_spinlock_key_t spinlock_key;
struct k_spinlock clock_mgmt_spinlock;
#endif

/*
 * Describes a clock setting. This structure records the
 * clock to configure, as well as the clock-specific configuration
 * data to pass to that clock
 */
struct clock_setting {
	const struct clk *const tgt_clk;
	const void *clock_config_data;
};

/*
 * Describes statically defined clock output states. Each state
 * contains an array of settings for parent nodes of this clock output,
 * a frequency that will result from applying those settings,
 */
struct clock_output_state {
	/* Number of clock nodes to configure */
	const uint8_t num_clocks;
	/* Clock configuration settings for each clock */
	const struct clock_setting clock_settings[];
};

/* Clock domain private data */
struct clock_domain_data {
	/* Statically defined clock output states */
	const struct clock_output_state *const *output_states;
	/* Number of output states */
	uint8_t num_output_states;
#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
	/*
	 * Array with the following contents:
	 * idx 0: number of active requests
	 * idx i + 1: number of requests that have marked state i as allowed
	 */
	uint8_t *request_states;
	/* Token for the consumer which has locked the clock */
	struct clock_management_data **consumer;
#endif
};

/* Clock output node private data */
struct clock_output_data {
	/* Parent clock of this output node */
	const struct clk *parent;
#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
	/* Token for the consumer which has locked the clock */
	struct clock_management_data **consumer;
	/* Start of the consumer array (defined by the linker) */
	struct clock_output *consumer_start;
	/* End of the consumer array (defined by the linker) */
	struct clock_output *consumer_end;
#endif
};

struct clock_notify_context {
	const struct clk *controller_clk; /* Clock controller associated with this notification */
	const void *controller_cfg; /* Clock controller config associated with this notification */
	struct clock_management_event event; /* Event associated with this notification */
};

/* Index in the "request_states" array for active request count */
#define CLOCK_OUTPUT_ACTIVE_REQUEST_COUNT_IDX 0
/* Start of array with the number of requests that have marked state i as allowed */
#define CLOCK_OUTPUT_REQUEST_COUNT_IDX 1

/* Section used to identify clock types */
TYPE_SECTION_START_EXTERN(struct clk, clk);
TYPE_SECTION_END_EXTERN(struct clk, clk_root);
TYPE_SECTION_END_EXTERN(struct clk, clk_mux);
TYPE_SECTION_END_EXTERN(struct clk, clk_controller);
TYPE_SECTION_END_EXTERN(struct clk, clk_leaf);
TYPE_SECTION_END_EXTERN(struct clk, clk_standard);

/*
 * Helper function to get the type of a clock.
 * Uses the section location to determine clock type.
 */
static uint8_t clock_get_type(const struct clk *clk_hw)
{
	/*
	 * Since all these sections are contiguous in ROM, we only need to check
	 * if a clock is within the clk section, and then just which section it
	 * lies before
	 */
	if (clk_hw < TYPE_SECTION_END(clk_root)) {
		return CLK_TYPE_ROOT;
	} else if (clk_hw < TYPE_SECTION_END(clk_standard)) {
		return CLK_TYPE_STANDARD;
	} else if (clk_hw < TYPE_SECTION_END(clk_mux)) {
		return CLK_TYPE_MUX;
	} else if (clk_hw < TYPE_SECTION_END(clk_controller)) {
		return CLK_TYPE_CONTROLLER;
	} else if (clk_hw < TYPE_SECTION_END(clk_leaf)) {
		return CLK_TYPE_LEAF;
	}
	__builtin_unreachable();
}

/*
 * The clock tree is walked iteratively. Walks that need to return to a clock
 * after visiting its parents or children record their path in a stack array
 * of this size, allocated on the caller's stack. Stacks are never shared, as
 * clock drivers may call back into the framework while a walk is in progress.
 */
#define CLOCK_TREE_MAX_DEPTH CONFIG_CLOCK_MANAGEMENT_MAX_TREE_DEPTH

/**
 * @brief Check the rate of a given clock
 *
 * This function is primarily used by the clock subsystem but drivers can call
 * into it as well where needed. It walks up the clock tree until it encounters
 * a clock whose rate is known or can be calculated, then calls recalc_rate on
 * each clock on the path back down to determine a final rate
 *
 * @param clk_hw Clock to check the rate for
 * @return clock rate on success, or negative value on error
 */
clock_freq_t clock_management_clk_rate(const struct clk *clk_hw)
{
	const struct clk *path[CLOCK_TREE_MAX_DEPTH];
	const struct clk *cur, *next;
	clock_freq_t current_rate = 0;
	size_t depth = 0;
	int ret;

	/*
	 * Walk up the tree, recording each clock whose rate must be calculated,
	 * until reaching a root clock, a clock with a cached rate, or a
	 * disconnected multiplexer.
	 */
	for (cur = clk_hw; cur != NULL; cur = next) {
#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
		if (cur->subsys_data->rate != 0) {
			current_rate = cur->subsys_data->rate;
			break;
		}
#endif
		if (clock_get_type(cur) == CLK_TYPE_ROOT) {
			/* Root clock, rate can be read directly */
			next = NULL;
		} else if (clock_get_type(cur) == CLK_TYPE_STANDARD) {
			/* Single parent clock, rate depends on the parent */
			next = GET_CLK_PARENT(cur);
		} else {
			/* Multi parent clock, rate matches the current parent */
			ret = clock_get_parent(cur);
			if (ret == -ENOTCONN) {
				/* Clock has no parent, it is disconnected */
				current_rate = 0;
				break;
			} else if (ret < 0) {
				/* Error getting parent */
				return ret;
			}
			next = GET_CLK_PARENTS(cur)[ret];
		}
		if (depth == ARRAY_SIZE(path)) {
			LOG_ERR("Clock tree depth exceeds %d", CLOCK_TREE_MAX_DEPTH);
			return -ENOSPC;
		}
		path[depth++] = cur;
	}

	/* Walk back down the recorded path, calculating the rate of each clock */
	for (; depth > 0; depth--) {
		cur = path[depth - 1];
		if (clock_get_type(cur) == CLK_TYPE_ROOT) {
			current_rate = clock_get_rate(cur);
		} else if (clock_get_type(cur) == CLK_TYPE_STANDARD) {
			current_rate = clock_recalc_rate(cur, current_rate);
		} else {
			/* Multi parent clock, rate matches the parent rate */
		}
		if (current_rate < 0) {
			return current_rate;
		}
		IF_ENABLED(CONFIG_CLOCK_MANAGEMENT_CLK_NAME, (
			LOG_DBG("Clock %s returns rate %d", cur->clk_name, current_rate);
		))
#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
		/* Cache rate */
		cur->subsys_data->rate = current_rate;
#endif
	}

	return current_rate;
}

#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME

/* Entry in the stack used by clk_disable_unused */
struct clock_disable_frame {
	/* Clock whose children are being visited */
	const struct clk *disable_clk;
	/* Next child of the clock to visit */
	const clock_handle_t *child;
};

/**
 * Helper function to disable unused clocks below a given clock
 *
 * This function will disable all children of the specified clock with a usage
 * count of zero, as well as the current clock if it is unused. Children are
 * always disabled before their parent.
 */
static void clk_disable_unused(const struct clk *clk_hw)
{
	struct clock_disable_frame stack[CLOCK_TREE_MAX_DEPTH];
	struct clock_disable_frame *frame;
	size_t depth = 1;

	stack[0].disable_clk = clk_hw;
	stack[0].child = clk_hw->children;

	while (depth > 0) {
		frame = &stack[depth - 1];
		if (*frame->child != CLOCK_LIST_END) {
			/* Visit the next child before this clock */
			if (depth == ARRAY_SIZE(stack)) {
				LOG_ERR("Clock tree depth exceeds %d", CLOCK_TREE_MAX_DEPTH);
			} else {
				stack[depth].disable_clk = clk_from_handle(*frame->child);
				stack[depth].child = stack[depth].disable_clk->children;
				depth++;
			}
			frame->child++;
			continue;
		}

		/* All children visited, check if the current clock is unused */
		if (frame->disable_clk->subsys_data->usage_cnt == 0) {
			/* Disable the clock */
			clock_onoff(frame->disable_clk, false);
		}
		depth--;
	}
}

#endif

/**
 * @brief Disable unused clocks within the system
 *
 * Disable unused clocks within the system. This API will gate all clocks in
 * the system with a usage count of zero, when CONFIG_CLOCK_MANAGEMENT_RUNTIME
 * is enabled.
 */
void clock_management_disable_unused(void)
{
#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
	STRUCT_SECTION_FOREACH_ALTERNATE(clk_root, clk, clk) {
		clk_disable_unused(clk);
	}
#endif
}

#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME

/* Entry in the stack used by clock_notify_children */
struct clock_notify_frame {
	/* Clock whose children are being notified */
	const struct clk *notify_clk;
	/* Next child of the clock to notify */
	const clock_handle_t *child;
	/* Rate of the clock before the reconfiguration */
	clock_freq_t old_rate;
	/* Rate of the clock after the reconfiguration */
	clock_freq_t new_rate;
};

/**
 * Helper function to deliver a reconfiguration event to a single clock
 *
 * Clock output nodes forward the event to their consumers. Any other clock
 * is pushed onto @p stack, so that its children are notified next.
 *
 * @param clk_hw Clock to notify
 * @param event Event with the old and new rate of @p clk_hw
 * @param stack Stack of clocks whose children are being notified
 * @param depth Number of entries in @p stack, updated if @p clk_hw is pushed
 * @return 0 if the clock accepted the event, nonzero value returned by a
 *         consumer callback, or negative error if the clock cannot change rate
 */
static int clock_notify_visit(const struct clk *clk_hw,
			      const struct clock_management_event *event,
			      struct clock_notify_frame *stack, size_t *depth)
{
	struct clock_management_event local = *event;
	const struct clock_output_data *data;
	const struct clock_output *consumer;
	struct clock_management_callback *cb;
	int ret;

	if (clk_hw->subsys_data->locked) {
		/* Clock is locked, cannot reconfigure */
		return -EPERM;
	}

	if (clock_get_type(clk_hw) != CLK_TYPE_LEAF) {
		/* Notify the children of this clock next */
		if (*depth == CLOCK_TREE_MAX_DEPTH) {
			LOG_ERR("Clock tree depth exceeds %d", CLOCK_TREE_MAX_DEPTH);
			return -ENOSPC;
		}
		stack[*depth].notify_clk = clk_hw;
		stack[*depth].child = clk_hw->children;
		stack[*depth].old_rate = event->old_rate;
		stack[*depth].new_rate = event->new_rate;
		(*depth)++;
		return 0;
	}

	/* Clock leaf (output node) */
	data = clk_hw->hw_data;
	if (*(data->consumer) != NULL) {
		/* Clock is locked */
		LOG_DBG("Clock is locked, cannot reconfigure");
		return -EBUSY;
	}
	/* Notify consumers */
	for (consumer = data->consumer_start;
	     consumer < data->consumer_end; consumer++) {
		cb = consumer->cb;
		if (cb->clock_callback != NULL) {
			ret = cb->clock_callback(&local, cb->user_data);
			if (ret != 0) {
				/* Consumer rejected new rate */
				return ret;
			}
		}
	}
	if (event->type == CLOCK_MANAGEMENT_POST_RATE_CHANGE) {
		/* Update the clock's shared data */
		clk_hw->subsys_data->rate = event->new_rate;
	}

	return 0;
}

/**
 * Helper function to calculate the rates of a child during a notification
 *
 * @param clk_hw Clock which will have rate reconfigured
 * @param child Child of @p clk_hw
 * @param ctx Context containing controller information for the reconfiguration
 * @param old_freq Rate of @p clk_hw before the reconfiguration
 * @param new_freq Rate of @p clk_hw after the reconfiguration
 * @param event Set to the old and new rate of @p child
 * @return 0 if @p child must be notified, 1 if @p child is not affected by the
 *         reconfiguration, or negative error if @p child rejects the new rate
 */
static int clock_notify_child_rates(const struct clk *clk_hw, const struct clk *child,
				    const struct clock_notify_context *ctx,
				    clock_freq_t old_freq, clock_freq_t new_freq,
				    struct clock_management_event *event)
{
	int ret, parent_idx;
	void *child_cfg;

	if (clock_get_type(child) == CLK_TYPE_LEAF) {
		/* Child is a clock output node, rate matches parent */
		event->new_rate = new_freq;
		event->old_rate = old_freq;
		return 0;
	} else if (clock_get_type(child) == CLK_TYPE_STANDARD) {
		/* Single parent clock, use recalc */
		if ((ctx->controller_clk != NULL) &&
		    clock_controller_query(ctx->controller_clk,
					   ctx->controller_cfg,
					   child, &child_cfg)) {
			/* child is reconfigured */
			event->new_rate = clock_configure_recalc(child, child_cfg,
								 new_freq);
		} else {
			event->new_rate = clock_recalc_rate(child, new_freq);
		}
		if (event->new_rate < 0) {
			IF_ENABLED(CONFIG_CLOCK_MANAGEMENT_CLK_NAME, (
				LOG_DBG("Clock %s rejected rate %u",
					clk_hw->clk_name, new_freq);
			))
			return event->new_rate;
		}
		event->old_rate = clock_recalc_rate(child, old_freq);
		if (event->old_rate < 0) {
			return event->old_rate;
		}
		return 0;
	} else if (clock_get_type(child) == CLK_TYPE_MUX) {
		/* Multi parent clock, see if it is connected */
		if ((ctx->controller_clk != NULL) &&
		    clock_controller_query(ctx->controller_clk,
					   ctx->controller_cfg,
					   child, &child_cfg)) {
			/* child is reconfigured, update frequencies */
			parent_idx = clock_mux_configure_recalc(child, child_cfg);
			event->new_rate = clock_management_clk_rate(
				GET_CLK_PARENTS(child)[parent_idx]);
			event->old_rate = clock_management_clk_rate(
				GET_CLK_PARENTS(child)[clock_get_parent(child)]);
		} else {
			parent_idx = clock_get_parent(child);
			if (parent_idx == -ENOTCONN) {
				/* Clock has no parent, it is disconnected */
				return 1;
			} else if (parent_idx < 0) {
				/* Error getting parent */
				return parent_idx;
			}
			if (GET_CLK_PARENTS(child)[parent_idx] != clk_hw) {
				/* Disconnected */
				return 1;
			}
			/* Clock is connected. Child rate will match parent */
			event->new_rate = new_freq;
			event->old_rate = old_freq;
		}
		ret = clock_mux_validate_parent(child, new_freq, parent_idx);
		if (ret < 0) {
			IF_ENABLED(CONFIG_CLOCK_MANAGEMENT_CLK_NAME, (
				LOG_DBG("Mux %s rejected rate %u, parent %s",
					child->clk_name, new_freq,
					GET_CLK_PARENTS(child)[parent_idx]->clk_name);
			))
			return ret;
		}
		return 0;
	}

	/* Clock controller. These don't take notifications. */
	return 1;
}

/**
 * Helper function to notify clock of reconfiguration event
 *
 * Walks the clock tree below @p clk_hw depth first. Each clock is notified
 * before its children, and its cached rate is updated after all of its
 * children have accepted a post rate change event.
 *
 * @param clk_hw Clock which will have rate reconfigured
 * @param ctx Context containing event information for the reconfiguration
 * @return 0 if notification chain succeeded, or error if not
 */
static int clock_notify_children(const struct clk *clk_hw,
				 const struct clock_notify_context *ctx)
{
	struct clock_notify_frame stack[CLOCK_TREE_MAX_DEPTH];
	struct clock_notify_frame *frame;
	struct clock_management_event event;
	const struct clk *child;
	size_t depth = 0;
	int ret;

	ret = clock_notify_visit(clk_hw, &ctx->event, stack, &depth);
	if (ret != 0) {
		return ret;
	}

	while (depth > 0) {
		frame = &stack[depth - 1];
		if (*frame->child == CLOCK_LIST_END) {
			/* All children of this clock were notified */
			if (ctx->event.type == CLOCK_MANAGEMENT_POST_RATE_CHANGE) {
				/* Update the clock's shared data */
				frame->notify_clk->subsys_data->rate = frame->new_rate;
			}
			depth--;
			continue;
		}

		/* Recalculate rate of the next child, then notify it */
		child = clk_from_handle(*frame->child);
		frame->child++;
		event = ctx->event;
		ret = clock_notify_child_rates(frame->notify_clk, child, ctx, frame->old_rate,
					       frame->new_rate, &event);
		if (ret < 0) {
			return ret;
		} else if (ret > 0) {
			/* Child is not affected */
			continue;
		}
		ret = clock_notify_visit(child, &event, stack, &depth);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

/**
 * Helper function to handle reconfiguration process for clock
 *
 * @param clk_hw Clock which will have rate reconfigured
 * @param cfg_param Configuration parameter to pass into clock_configure
 * @return 0 if change was applied successfully, or error if not
 */
static int clock_tree_configure(const struct clk *clk_hw,
				const void *cfg_param)
{
	clock_freq_t current_rate, new_rate, parent_rate;
	int ret, parent_idx;
	struct clock_notify_context ctx = { 0 };

	if (clock_get_type(clk_hw) == CLK_TYPE_ROOT) {
		current_rate =  clock_get_rate(clk_hw);
		if (current_rate < 0) {
			return current_rate;
		}
		new_rate = clock_root_configure_recalc(clk_hw,
					cfg_param);
		if (new_rate < 0) {
			return new_rate;
		}
	} else if (clock_get_type(clk_hw) == CLK_TYPE_STANDARD) {
		/* Single parent clock */
		parent_rate = clock_management_clk_rate(
			GET_CLK_PARENT(clk_hw));
		if (parent_rate < 0) {
			return parent_rate;
		}
		current_rate = clock_recalc_rate(clk_hw, parent_rate);
		if (current_rate < 0) {
			return current_rate;
		}
		new_rate = clock_configure_recalc(clk_hw, cfg_param,
					     parent_rate);
		if (new_rate < 0) {
			return new_rate;
		}
	} else if (clock_get_type(clk_hw) == CLK_TYPE_CONTROLLER) {
		/*
		 * Clock controllers don't recalculate directly, they configure
		 * other nodes. Record the clock controller in the context.
		 */
		ctx.controller_clk = clk_hw;
		ctx.controller_cfg = cfg_param;
		current_rate = new_rate = 0;
	} else {
		/* Multi parent clock */
		current_rate = clock_management_clk_rate(clk_hw);
		if (current_rate < 0) {
			return current_rate;
		}
		/* Get new parent rate */
		parent_idx = clock_mux_configure_recalc(clk_hw, cfg_param);
		if (parent_idx < 0) {
			return parent_idx;
		}
		new_rate = clock_management_clk_rate(GET_CLK_PARENTS(clk_hw)[parent_idx]);
		if (new_rate < 0) {
			return new_rate;
		}
		ret = clock_mux_validate_parent(clk_hw, new_rate, parent_idx);
		if (ret < 0) {
			IF_ENABLED(CONFIG_CLOCK_MANAGEMENT_CLK_NAME, (
				LOG_DBG("Mux %s rejected rate %u, parent %s",
					clk_hw->clk_name, new_rate,
					GET_CLK_PARENTS(clk_hw)[parent_idx]->clk_name);
			))
			return ret;
		}
	}

	ctx.event.old_rate = current_rate;
	ctx.event.new_rate = new_rate;

	/* Validate children can accept rate */
	ctx.event.type = CLOCK_MANAGEMENT_QUERY_RATE_CHANGE;
	ret = clock_notify_children(clk_hw, &ctx);
	if (ret < 0) {
		return ret;
	}
	/* Now, notify children rates will change */
	ctx.event.type = CLOCK_MANAGEMENT_PRE_RATE_CHANGE;
	ret = clock_notify_children(clk_hw, &ctx);
	if (ret < 0) {
		return ret;
	}
	/* Apply the new rate */
	ret = clock_configure(clk_hw, cfg_param);
	if (ret < 0) {
		return ret;
	}
	/* Now, notify children rates have changed */
	ctx.event.type = CLOCK_MANAGEMENT_POST_RATE_CHANGE;
	ret = clock_notify_children(clk_hw, &ctx);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

/**
 * @brief Checks the children of a clock to validate they can support a given rate
 *
 * This function will validate that children of the provided clock can support
 * the new rate proposed. Some clock implementations may need to call this if
 * they will reconfigure into intermediate states in the process of changing
 * their rate, to make sure the clock tree can also support those rates.
 *
 * @param clk_hw Clock to check children for
 * @param new_rate Proposed new rate of the clock
 * @return 0 if all children can support the new rate, or negative value on error
 */
int clock_children_check_rate(const struct clk *clk_hw, clock_freq_t new_rate)
{
	clock_freq_t current_rate;
	struct clock_notify_context ctx = { 0 };

	current_rate = clock_management_clk_rate(clk_hw);
	if (current_rate < 0) {
		return current_rate;
	}
	ctx.event.type = CLOCK_MANAGEMENT_QUERY_RATE_CHANGE;
	ctx.event.old_rate = current_rate;
	ctx.event.new_rate = new_rate;
	return clock_notify_children(clk_hw, &ctx);
}

/**
 * @brief Lock a clock output to block further reconfiguration
 *
 * Locks a clock output, preventing any reconfiguration of the output or its
 * parent clocks until @ref clock_management_unlock is called by the same clock
 * consumer. The lock applies to all consumers, including the consumer holding
 * it: any request that would reconfigure the output or its parents will fail
 * with -EBUSY. Requests that do not reconfigure the output or its parents are
 * unaffected.
 * @param data Clock management data structure for the device
 * @param clk clock output to lock
 * @return 0 on success
 * @return -EINVAL if parameters are invalid
 * @return -EBUSY if the clock is already locked by another consumer
 */
int clock_management_lock(const struct clock_management_data *data, clock_output_t clk)
{
	const struct clock_output_data *clk_data;

	if (!data || clk >= data->num_outputs) {
		return -EINVAL;
	}
	clk_data = GET_CLK_CORE(data->clock_outputs[clk])->hw_data;
	/* Set the lock token on the clock output */
	if (*(clk_data->consumer) == data) {
		/* Clock is already locked by us, no-op */
		return 0;
	} else if (*(clk_data->consumer) != NULL) {
		/* Clock is already locked by another consumer */
		return -EBUSY;
	}
	/* Mark clock as locked */
	*(clk_data->consumer) = (struct clock_management_data *)data;
	return 0;
}

/**
 * @brief Unlock a clock output to allow further reconfiguration
 *
 * Unlocks a clock output, allowing any reconfiguration to occur to the
 * clock. Should only be called by a consumer that has previously locked the
 * clock using @ref clock_management_lock.
 * @param data Clock management data structure for the device
 * @param clk clock output to unlock
 * @return 0 on success, or if the clock output is not locked
 * @return -EINVAL if parameters are invalid
 * @return -EPERM if the clock output is locked by another consumer
 */
int clock_management_unlock(const struct clock_management_data *data, clock_output_t clk)
{
	const struct clock_output_data *clk_data;

	if (!data || clk >= data->num_outputs) {
		return -EINVAL;
	}
	clk_data = GET_CLK_CORE(data->clock_outputs[clk])->hw_data;
	if (*(clk_data->consumer) == NULL) {
		/* Clock is already unlocked */
		return 0;
	} else if (*(clk_data->consumer) != data) {
		/* Clock is locked by another consumer */
		return -EPERM;
	}
	/* Mark clock as unlocked */
	*(clk_data->consumer) = NULL;
	return 0;
}

#else /* CONFIG_CLOCK_MANAGEMENT_RUNTIME */

/**
 * @brief Checks the children of a clock to validate they can support a given rate
 *
 * This function will validate that children of the provided clock can support
 * the new rate proposed. Some clock implementations may need to call this if
 * they will reconfigure into intermediate states in the process of changing
 * their rate, to make sure the clock tree can also support those rates.
 *
 * @param clk_hw Clock to check children for
 * @param new_rate Proposed new rate of the clock
 * @return 0 if all children can support the new rate, or negative value on error
 */
int clock_children_check_rate(const struct clk *clk_hw, clock_freq_t new_rate)
{
	/* No-op */
	return 0;
}

/**
 * Helper function to handle reconfiguration process for clock
 *
 * @param clk_hw Clock which will have rate reconfigured
 * @param cfg_param Configuration parameter to pass into clock_configure
 * @return 0 if change was applied successfully, or error if not
 */
static int clock_tree_configure(const struct clk *clk_hw,
				const void *cfg_param)
{
	return -ENOTSUP;
}

#endif

#if defined(CONFIG_CLOCK_MANAGEMENT_SET_RATE)

/* Entry in the stack used by clock_management_round_internal */
struct clock_round_frame {
	/* Clock being evaluated */
	const struct clk *round_clk;
	/* Multiplexer only: best rate offered by the parents evaluated so far */
	clock_freq_t best_rate;
	/* Multiplexer only: distance from best_rate to the requested rate */
	uint32_t best_delta;
	/* Multiplexer only: index of the parent being evaluated */
	int parent_idx;
	/* Multiplexer only: index of the parent offering best_rate */
	int best_parent;
};

/**
 * Helper function to determine the best rate of a root clock for a request
 *
 * @param clk_hw Root clock to find configuration for
 * @param req_freq Requested clock frequency
 * @return best possible rate on success, or negative value on error
 */
static clock_freq_t clock_round_root(const struct clk *clk_hw, clock_freq_t req_freq)
{
	int ret;
	clock_freq_t current_rate, best_rate;
	struct clock_notify_context ctx = { 0 };

	/* No need to check parents */
	current_rate = clock_get_rate(clk_hw);
	if (current_rate < 0) {
		return current_rate;
	}
	best_rate = clock_root_best_rate(clk_hw, req_freq, false);
	if (best_rate < 0) {
		/* Clock can't reconfigure, use the current rate */
		best_rate = current_rate;
	}
	ctx.event.type = CLOCK_MANAGEMENT_QUERY_RATE_CHANGE;
	ctx.event.old_rate = current_rate;
	ctx.event.new_rate = best_rate;
	ret = clock_notify_children(clk_hw, &ctx);
	if (ret < 0) {
		return ret;
	}

	return best_rate;
}

/**
 * Helper function to determine the best rate of a single parent clock for a
 * request, given the best rate its parent can offer
 *
 * @param clk_hw Clock to find configuration for
 * @param req_freq Requested clock frequency
 * @param parent_rate Best rate offered by the parent, or negative error
 * @return best possible rate on success, or negative value on error
 */
static clock_freq_t clock_round_standard(const struct clk *clk_hw, clock_freq_t req_freq,
					 clock_freq_t parent_rate)
{
	int ret;
	clock_freq_t current_rate, best_rate;
	struct clock_notify_context ctx = { 0 };

	if (parent_rate < 0) {
		return parent_rate;
	}
	current_rate = clock_management_clk_rate(clk_hw);
	if (current_rate < 0) {
		return current_rate;
	}
	/* Check what rate this clock can offer with its parent offering */
	best_rate = clock_best_rate(clk_hw, req_freq, parent_rate, false);
	if (best_rate < 0) {
		/* Clock can't reconfigure, use the current rate */
		best_rate = current_rate;
	}
	ctx.event.type = CLOCK_MANAGEMENT_QUERY_RATE_CHANGE;
	ctx.event.old_rate = current_rate;
	ctx.event.new_rate = best_rate;
	ret = clock_notify_children(clk_hw, &ctx);
	if (ret < 0) {
		return ret;
	}

	return best_rate;
}

/**
 * Helper function to evaluate the rate a multiplexer parent can offer.
 * If the rate is usable and closer to the request than the rates offered by
 * previously evaluated parents, it is recorded as the best rate.
 *
 * @param frame Multiplexer being evaluated. frame->parent_idx is the parent
 *              offering @p cand_rate
 * @param req_freq Requested clock frequency
 * @param cand_rate Best rate offered by the parent, or negative error
 */
static void clock_round_mux_candidate(struct clock_round_frame *frame, clock_freq_t req_freq,
				      clock_freq_t cand_rate)
{
	int ret;
	uint32_t delta;
	clock_freq_t current_rate;
	const struct clk *clk_hw = frame->round_clk;
	struct clock_notify_context ctx = { 0 };

	/* If the parent fails for any reason, just skip it */
	if (cand_rate < 0) {
		return; /* Not a candidate */
	}
	ret = clock_mux_validate_parent(clk_hw, cand_rate, frame->parent_idx);
	if (ret < 0) {
		return; /* Not a candidate */
	}
	current_rate = clock_management_clk_rate(clk_hw);
	if (current_rate < 0) {
		return; /* Not a candidate */
	}
	IF_ENABLED(CONFIG_CLOCK_MANAGEMENT_CLK_NAME, (
		LOG_DBG("Mux %s offers rate %u from parent %s",
			clk_hw->clk_name, cand_rate,
			GET_CLK_PARENTS(clk_hw)[frame->parent_idx]->clk_name);
	))
	/* Validate that this rate can work for the children */
	ctx.event.type = CLOCK_MANAGEMENT_QUERY_RATE_CHANGE;
	ctx.event.old_rate = current_rate;
	ctx.event.new_rate = cand_rate;
	ret = clock_notify_children(clk_hw, &ctx);
	if (ret < 0) {
		/* Clock won't be able to reconfigure for this rate */
		return;
	}
	delta = abs(cand_rate - req_freq);
	if (delta < frame->best_delta) {
		frame->best_delta = delta;
		frame->best_rate = cand_rate;
		frame->best_parent = frame->parent_idx;
	}
}

/**
 * @brief Helper function to determine best clock configuration for a request
 *
 * This helper function determines the best clock configuration for a given
 * request. The function will select the clock configuration that results in a
 * frequency closest to the requested frequency.
 *
 * The clock tree is walked up from @p clk_hw to the root clocks. Each clock
 * is evaluated once the best rate its parent can offer is known. Multiplexers
 * do not support round_rate, so every parent of a multiplexer is evaluated
 * and the one offering the rate closest to the request is selected.
 *
 * @param clk_hw Clock to find configuration for
 * @param req_freq Requested clock frequency
 * @param best_parent If not NULL and @p clk_hw is a multiplexer, set to the
 *                    index of the parent offering the best rate
 * @return best possible rate on success, or negative value on error
 */
static clock_freq_t clock_management_round_internal(const struct clk *clk_hw,
						    clock_freq_t req_freq,
						    int *best_parent)
{
	struct clock_round_frame stack[CLOCK_TREE_MAX_DEPTH];
	struct clock_round_frame *frame;
	const struct clk_mux_subsys_data *mux_data;
	const struct clk *next = clk_hw;
	clock_freq_t rate = 0;
	size_t depth = 0;

	while (true) {
		if (next != NULL) {
			/* Start evaluating the next clock */
			if (clock_get_type(next) == CLK_TYPE_ROOT) {
				/* Root clock can be evaluated immediately */
				rate = clock_round_root(next, req_freq);
			} else if (depth == ARRAY_SIZE(stack)) {
				LOG_ERR("Clock tree depth exceeds %d", CLOCK_TREE_MAX_DEPTH);
				rate = -ENOSPC;
			} else if (clock_get_type(next) == CLK_TYPE_MUX) {
				/* Evaluate the first parent of this multiplexer */
				frame = &stack[depth++];
				frame->round_clk = next;
				frame->best_delta = UINT32_MAX;
				frame->parent_idx = 0;
				mux_data = next->hw_data;
				if (mux_data->parent_cnt > 0) {
					next = mux_data->parents[0];
					continue;
				}
				/* No parents to evaluate */
				depth--;
				rate = -ENOTSUP;
			} else {
				/* Standard clock, check what rate the parent can offer */
				frame = &stack[depth++];
				frame->round_clk = next;
				next = GET_CLK_PARENT(next);
				continue;
			}
			next = NULL;
		}

		/* Pass the rate of the clock just evaluated to its child */
		if (depth == 0) {
			return rate;
		}
		frame = &stack[depth - 1];
		if (clock_get_type(frame->round_clk) == CLK_TYPE_MUX) {
			mux_data = frame->round_clk->hw_data;
			clock_round_mux_candidate(frame, req_freq, rate);
			frame->parent_idx++;
			if (frame->parent_idx < mux_data->parent_cnt) {
				/* Evaluate the next parent of this multiplexer */
				next = mux_data->parents[frame->parent_idx];
				continue;
			}
			/* If we didn't find a suitable clock, indicate error here */
			if (frame->best_delta == UINT32_MAX) {
				rate = -ENOTSUP;
			} else {
				rate = frame->best_rate;
				if ((depth == 1) && (best_parent != NULL)) {
					*best_parent = frame->best_parent;
				}
			}
		} else {
			rate = clock_round_standard(frame->round_clk, req_freq, rate);
		}
		depth--;
	}
}

/* Entry in the stack used by clock_management_set_internal */
struct clock_set_frame {
	/* Clock being configured */
	const struct clk *set_clk;
	/* Rate of the clock before it is configured */
	clock_freq_t old_rate;
	/* Multiplexer only: index of the parent to select */
	int best_parent;
};

/**
 * Helper function to apply the best clock configuration for a request to a
 * single clock, once its parent has been configured
 *
 * @param frame Clock to configure
 * @param req_freq Requested clock frequency
 * @param parent_rate New rate of the parent of the clock. Unused for root clocks
 * @return new rate on success, or negative value on error
 */
static clock_freq_t clock_set_clock(const struct clock_set_frame *frame,
				    clock_freq_t req_freq, clock_freq_t parent_rate)
{
	int ret;
	const struct clk *clk_hw = frame->set_clk;
	struct clock_notify_context ctx = { 0 };

	ctx.event.old_rate = frame->old_rate;
	if (clock_get_type(clk_hw) == CLK_TYPE_MUX) {
		/* Rate matches the new rate of the best parent */
		ctx.event.new_rate = parent_rate;
		ctx.event.type = CLOCK_MANAGEMENT_PRE_RATE_CHANGE;
		ret = clock_notify_children(clk_hw, &ctx);
		if (ret < 0) {
			return ret;
		}
		ret = clock_set_parent(clk_hw, frame->best_parent);
		if (ret < 0) {
			return ret;
		}
		ctx.event.type = CLOCK_MANAGEMENT_POST_RATE_CHANGE;
		ret = clock_notify_children(clk_hw, &ctx);
		if (ret < 0) {
			return ret;
		}
	} else if (clock_get_type(clk_hw) == CLK_TYPE_ROOT) {
		ctx.event.new_rate = clock_management_round_internal(clk_hw, req_freq, NULL);
		if (ctx.event.new_rate < 0) {
			return ctx.event.new_rate;
		}
		ctx.event.type = CLOCK_MANAGEMENT_PRE_RATE_CHANGE;
		ret = clock_notify_children(clk_hw, &ctx);
		if (ret < 0) {
			return ret;
		}
		/* Root clock parent can be set directly (base case) */
		ctx.event.new_rate = clock_root_best_rate(clk_hw, ctx.event.new_rate, true);
		if (ctx.event.new_rate < 0) {
			return ctx.event.new_rate;
		}
		ctx.event.type = CLOCK_MANAGEMENT_POST_RATE_CHANGE;
		ret = clock_notify_children(clk_hw, &ctx);
		if (ret < 0) {
			return ret;
		}
	} else {
		/* Parent rate is already set, now set child rate */
		ctx.event.new_rate = clock_management_round_internal(clk_hw, req_freq, NULL);
		if (ctx.event.new_rate < 0) {
			return ctx.event.new_rate;
		}
		ctx.event.type = CLOCK_MANAGEMENT_PRE_RATE_CHANGE;
		ret = clock_notify_children(clk_hw, &ctx);
		if (ret < 0) {
			return ret;
		}
		ctx.event.new_rate = clock_best_rate(clk_hw, ctx.event.new_rate, parent_rate, true);
		if (ctx.event.new_rate < 0) {
			return ctx.event.new_rate;
		}
		ctx.event.type = CLOCK_MANAGEMENT_POST_RATE_CHANGE;
		ret = clock_notify_children(clk_hw, &ctx);
		if (ret < 0) {
			return ret;
		}
	}
	return ctx.event.new_rate;
}

/**
 * @brief Helper function to set best clock configuration for a request
 *
 * This helper function determines the best clock configuration for a given
 * frequency request and applies it to the clock tree.
 *
 * The clock tree is walked up from @p clk_hw to a root clock, recording the
 * current rate of each clock and selecting the best parent of each
 * multiplexer. The path is then walked back down, configuring each clock
 * after its parent has been configured.
 *
 * @param clk_hw Clock to find configuration for
 * @param req_freq Requested clock frequency
 * @return new rate on success, or negative value on error
 */
static clock_freq_t clock_management_set_internal(const struct clk *clk_hw,
						  clock_freq_t req_freq)
{
	struct clock_set_frame stack[CLOCK_TREE_MAX_DEPTH];
	struct clock_set_frame *frame;
	const struct clk *cur;
	clock_freq_t rate = 0;
	size_t depth;

	for (cur = clk_hw, depth = 0; cur != NULL; depth++) {
		if (depth == ARRAY_SIZE(stack)) {
			LOG_ERR("Clock tree depth exceeds %d", CLOCK_TREE_MAX_DEPTH);
			return -ENOSPC;
		}
		frame = &stack[depth];
		frame->set_clk = cur;
		frame->old_rate = clock_management_clk_rate(cur);
		if (frame->old_rate < 0) {
			return frame->old_rate;
		}
		if (clock_get_type(cur) == CLK_TYPE_MUX) {
			/* Find the best parent and select that one */
			rate = clock_management_round_internal(cur, req_freq,
							       &frame->best_parent);
			if (rate < 0) {
				return rate;
			}
			cur = GET_CLK_PARENTS(cur)[frame->best_parent];
		} else if (clock_get_type(cur) == CLK_TYPE_ROOT) {
			/* Root clock can be set directly */
			cur = NULL;
		} else {
			/* Set parent rate, then child rate */
			cur = GET_CLK_PARENT(cur);
		}
	}

	/* Configure each clock, starting from the root clock */
	for (; depth > 0; depth--) {
		rate = clock_set_clock(&stack[depth - 1], req_freq, rate);
		if (rate < 0) {
			return rate;
		}
	}

	return rate;
}

/**
 * @brief Determine the best rate a clock can produce, and optionally apply it
 *
 * When @p commit is false, determines the best rate a clock can produce using
 * its parents without modifying hardware. When @p commit is true, also applies
 * the rate to hardware.
 *
 * @param clk_hw Clock to query/set rate for
 * @param rate_req Requested rate
 * @param commit if true, apply the rate to hardware
 * @return best possible rate on success, or negative value on error
 */
clock_freq_t clock_management_best_rate(const struct clk *clk_hw, clock_freq_t rate_req,
										bool commit)
{
	if (commit) {
		return clock_management_set_internal(clk_hw, rate_req);
	}

	return clock_management_round_internal(clk_hw, rate_req, NULL);
}

#endif /* CONFIG_CLOCK_MANAGEMENT_SET_RATE */

/**
 * Helper function to apply a clock state
 *
 * @param clk_hw Clock output to apply clock state for
 * @param clk_state State to apply
 * @return 0 if state applied successfully, or error returned from
 * `clock_configure` if not
 */
static int clock_apply_state(const struct clk *clk_hw,
			     const struct clock_output_state *clk_state)
{
	int ret;

	for (uint8_t i = 0; i < clk_state->num_clocks; i++) {
		const struct clock_setting *cfg = &clk_state->clock_settings[i];

		if (IS_ENABLED(CONFIG_CLOCK_MANAGEMENT_RUNTIME)) {
			ret = clock_tree_configure(cfg->tgt_clk,
						   cfg->clock_config_data);
		} else {
			ret = clock_configure(cfg->tgt_clk, cfg->clock_config_data);
		}

		if (ret < 0) {
			/* Configure failed, exit */
			return ret;
		}
	}
	return 0;
}

/**
 * @brief Get clock rate for given output
 *
 * Gets output clock rate in Hz for provided clock output.
 * @param data Clock management data structure for the device
 * @param clk Clock output to read rate of
 * @return -EINVAL if parameters are invalid
 * @return -ENOSYS if clock does not implement get_rate API
 * @return -EIO if clock could not be read
 * @return frequency of clock output in HZ
 */
int clock_management_get_rate(const struct clock_management_data *data, clock_output_t clk)
{
	const struct clock_output_data *output_data;
	int ret;

	if (!data || clk >= data->num_outputs) {
		return -EINVAL;
	}

	CLOCK_MGMT_LOCK();

	output_data = GET_CLK_CORE(data->clock_outputs[clk])->hw_data;
	/* Read rate */
	ret = clock_management_clk_rate(output_data->parent);

	CLOCK_MGMT_UNLOCK();
	return ret;
}

static int clock_management_onoff(const struct clk *clk_hw, bool on)
{
	const struct clk *child = clk_hw, *parent;
	int ret = 0;

	/* Walk up parents tree, turning on clocks as we go */
	while (true) {
#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
		if ((child->subsys_data->usage_cnt == 1) && (!on)) {
			/* Turn off the clock */
			ret = clock_onoff(child, on);
		} else if ((child->subsys_data->usage_cnt == 0) && (on)) {
			/* Turn on the clock */
			ret = clock_onoff(child, on);
		}
		if (ret < 0) {
			return ret;
		}
		child->subsys_data->usage_cnt += on ? (1) : (-1);
#else
		ret = clock_onoff(child, on);
		if (ret < 0) {
			return ret;
		}
#endif
		/* Get parent clock */
		if (clock_get_type(child) == CLK_TYPE_ROOT) {
			/* No parent clock, we're done */
			break;
		} else if (clock_get_type(child) == CLK_TYPE_STANDARD) {
			/* Single parent clock */
			parent = GET_CLK_PARENT(child);
		} else {
			/* Multi parent clock */
			ret = clock_get_parent(child);
			if (ret == -ENOTCONN) {
				/* Clock has no parent, it is disconnected */
				return 0;
			} else if (ret < 0) {
				/* Error getting parent */
				return ret;
			}
			parent = GET_CLK_PARENTS(child)[ret];
		}
		child = parent;
	}

	return ret;
}

/**
 * @brief Enable a clock output and its sources
 *
 * Turns a clock output and its sources on. This function will
 * unconditionally enable the clock and its sources.
 * @param data Clock management data structure for the device
 * @param clk clock output to turn on
 * @return -EINVAL if parameters are invalid
 * @return -ENOSYS if clock does not implement on_off API
 * @return -EIO if clock could not be turned on
 * @return -EBUSY if clock cannot be modified at this time
 * @return negative errno for other error turning clock on or off
 * @return 0 on success
 */
int clock_management_on(const struct clock_management_data *data, clock_output_t clk)
{
	const struct clock_output_data *output_data;
	int ret;

	if (!data || clk >= data->num_outputs) {
		return -EINVAL;
	}

	output_data = GET_CLK_CORE(data->clock_outputs[clk])->hw_data;

	CLOCK_MGMT_LOCK();

	ret = clock_management_onoff(output_data->parent, true);

	CLOCK_MGMT_UNLOCK();
	return ret;
}

/**
 * @brief Disable a clock output and its sources
 *
 * Turns a clock output and its sources off. This function will
 * unconditionally disable the output and its sources.
 * @param data Clock management data structure for the device
 * @param clk clock output to turn off
 * @return -EINVAL if parameters are invalid
 * @return -ENOSYS if clock does not implement on_off API
 * @return -EIO if clock could not be turned off
 * @return -EBUSY if clock cannot be modified at this time
 * @return negative errno for other error turning clock on or off
 * @return 0 on success
 */
int clock_management_off(const struct clock_management_data *data, clock_output_t clk)
{
	const struct clock_output_data *output_data;
	int ret;

	if (!data || clk >= data->num_outputs) {
		return -EINVAL;
	}

	output_data = GET_CLK_CORE(data->clock_outputs[clk])->hw_data;

	CLOCK_MGMT_LOCK();

	ret = clock_management_onoff(output_data->parent, false);

	CLOCK_MGMT_UNLOCK();
	return ret;
}

#ifdef CONFIG_CLOCK_MANAGEMENT_SET_RATE

/**
 * @brief Request a frequency for the clock output
 *
 * Requests a new rate for a clock output. The clock will configure to
 * the closest available state to the requested frequency. Requires
 * `CONFIG_CLOCK_MANAGEMENT_SET_RATE` to be set.
 * @param data Clock management data structure for the device
 * @param clk Clock output to request rate for
 * @param freq Rate request for clock output
 * @return -EINVAL if parameters are invalid
 * @return -ENOENT if request could not be satisfied
 * @return -EPERM if clock is not configurable
 * @return -EIO if configuration of a clock failed
 * @return -ENOTSUP if clock management set rate is not supported
 * @return frequency of clock output in HZ on success
 */
int clock_management_req_rate(const struct clock_management_data *data, clock_output_t clk,
			      clock_freq_t freq)
{
	const struct clock_output_data *output_data;
	clock_freq_t ret = -ENOENT;

	if (!data || clk >= data->num_outputs) {
		return -EINVAL;
	}

	CLOCK_MGMT_LOCK();

	output_data = GET_CLK_CORE(data->clock_outputs[clk])->hw_data;

#ifdef CONFIG_CLOCK_MANAGEMENT_CLK_NAME
	LOG_DBG("Request for rate %u issued to clock %s",
		freq, GET_CLK_CORE(data->clock_outputs[clk])->clk_name);
#endif

	ret = clock_management_round_internal(output_data->parent, freq, NULL);

	if (ret >= 0) {
		ret = clock_management_set_internal(output_data->parent, freq);
	}

	CLOCK_MGMT_UNLOCK();
	return ret;
}

#endif

#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME

/**
 * @brief Helper to apply or remove votes for a clock management request
 *
 * This function will apply or remove votes for clock output states based
 * on the provided request.
 * @param request Clock management request to apply or remove votes for
 * @param apply true to apply the request, false to remove it
 */
void clock_management_eval_request(const struct clock_management_request *request, bool apply)
{
	const struct clk *clk_hw;
	const struct clock_domain_data *domain_data;
	uint8_t num_states;
	uint8_t *active_request_count;
	uint8_t *allowed_state_count;


	for (uint8_t i = 0; i < request->num_domains; i++) {
		clk_hw = request->clk_reqs[i].domain_clk;
		domain_data = clk_hw->hw_data;
		num_states = domain_data->num_output_states;
		active_request_count = domain_data->request_states +
			CLOCK_OUTPUT_ACTIVE_REQUEST_COUNT_IDX;
		allowed_state_count = domain_data->request_states +
			CLOCK_OUTPUT_REQUEST_COUNT_IDX;
		if (apply) {
			*active_request_count += 1;
		} else {
			*active_request_count -= 1;
		}
		for (uint8_t j = 0; j < num_states; j++) {
			if ((BIT(j) & request->clk_reqs[i].allowed_states) == 0) {
				/* This state is not allowed for this clock */
				continue;
			}
			if (apply) {
				/* Add a vote for this state */
				allowed_state_count[j]++;
			} else {
				/* Remove a vote for this state */
				allowed_state_count[j]--;
			}
		}
	}
}

#endif

/**
 * @brief Helper to apply the best clock states for a clock management request
 *
 * This helper evaluates each clock in a request and applies the best clock
 * state based on the votes.
 * @param data Clock management data structure the request is a member of
 * @param request Clock management request to evaluate
 * @param apply true to apply the request, false to remove it
 * @return 0 on success, or negative value on error
 */
int clock_management_best_states(const struct clock_management_data *data,
			const struct clock_management_request *request, bool apply)
{
	const struct clk *clk_hw;
	const struct clock_domain_data *domain_data;
	int ret = 0;
	uint8_t num_states;
	uint8_t *active_request_count;
	uint8_t *allowed_state_count;

#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
	/* Make sure all domains affected by this request are unlocked */
	for (uint8_t i = 0; i < request->num_domains; i++) {
		clk_hw = request->clk_reqs[i].domain_clk;
		domain_data = clk_hw->hw_data;
		if ((*(domain_data->consumer) != NULL) &&
			(*(domain_data->consumer) != data)) {
			/* domain is locked by another consumer */
			return -EPERM;
		}
	}
	for (uint8_t i = 0; i < request->num_domains; i++) {
		clk_hw = request->clk_reqs[i].domain_clk;
		domain_data = clk_hw->hw_data;
		/* Unlock the domain */
		*(domain_data->consumer) = NULL;
	}
#endif

	for (uint8_t i = 0; i < request->num_domains; i++) {
		clk_hw = request->clk_reqs[i].domain_clk;
		domain_data = clk_hw->hw_data;
		num_states = domain_data->num_output_states;
#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
		active_request_count = domain_data->request_states +
			CLOCK_OUTPUT_ACTIVE_REQUEST_COUNT_IDX;
		allowed_state_count = domain_data->request_states +
			CLOCK_OUTPUT_REQUEST_COUNT_IDX;
		if (*active_request_count == 0) {
			/* No active requests, no need to apply a state */
			continue;
		}
#endif /* CONFIG_CLOCK_MANAGEMENT_RUNTIME */
		/*
		 * States are already sorted by rank, so the first
		 * state we find that satisfies all active requests is the best one
		 */
		uint8_t j;

		for (j = 0; j < num_states; j++) {
			if (IS_ENABLED(CONFIG_CLOCK_MANAGEMENT_RUNTIME) &&
				(allowed_state_count[j] < *active_request_count)) {
				/* Not all requests have voted for this state, skip it */
				continue;
			} else if (apply && ((BIT(j) & request->clk_reqs[i].allowed_states) == 0)) {
				/* This state is not allowed for this clock, skip it */
				continue;
			}
			/* If both checks pass, found a valid state */
			IF_ENABLED(CONFIG_CLOCK_MANAGEMENT_CLK_NAME, (
				LOG_DBG("Applying state %d for clock %s",
					j, clk_hw->clk_name);
			))
			ret = clock_apply_state(clk_hw, domain_data->output_states[j]);
			if (ret < 0) {
				/* Failed to apply state, exit */
				return ret;
			}
			/* No need to search further states */
			break;
		}
		if (j == num_states) {
			/* No state satisfies all active requests for this domain */
			IF_ENABLED(CONFIG_CLOCK_MANAGEMENT_CLK_NAME, (
				LOG_DBG("No state satisfies all requests for domain %s",
					clk_hw->clk_name);
			))
			return -ENOENT;
		}
	}

#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
	if (request->locking && apply) {
		for (uint8_t i = 0; i < request->num_domains; i++) {
			clk_hw = request->clk_reqs[i].domain_clk;
			domain_data = clk_hw->hw_data;
			/* Lock the domain */
			*(domain_data->consumer) = (struct clock_management_data *)data;
		}
	}
#endif
	return ret;
}

#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
/**
 * @brief Helper to change locks for a clock request
 *
 * Applies or removes lock bit for all clocks affected by a request
 * @param request Clock management request to modify locks for
 * @param lock true to apply locks, false to release them
 */
void clock_management_mod_locks(const struct clock_management_request *request, bool lock)
{
	const struct clk *clk_hw;
	const struct clock_domain_data *domain_data;
	uint8_t num_states;
	uint8_t *active_request_count;
	uint8_t *allowed_state_count;

	for (uint8_t i = 0; i < request->num_domains; i++) {
		clk_hw = request->clk_reqs[i].domain_clk;
		domain_data = clk_hw->hw_data;
		num_states = domain_data->num_output_states;
		active_request_count = domain_data->request_states +
			CLOCK_OUTPUT_ACTIVE_REQUEST_COUNT_IDX;
		allowed_state_count = domain_data->request_states +
			CLOCK_OUTPUT_REQUEST_COUNT_IDX;
		/*
		 * States are already sorted by rank, so the first
		 * state we find that satisfies all active requests is the best one
		 */
		for (uint8_t j = 0; j < num_states; j++) {
			if (allowed_state_count[j] < *active_request_count) {
				/* Not all requests have voted for this state, skip it */
				continue;
			} else if ((BIT(j) & request->clk_reqs[i].allowed_states) == 0) {
				/* This state is not allowed for this clock, skip it */
				continue;
			}
			/* If both checks pass, found a valid state. Modify locks */
			for (uint8_t k = 0; k < domain_data->output_states[j]->num_clocks; k++) {
				const struct clk *cfg_clk;

				cfg_clk = domain_data->output_states[j]->clock_settings[k].tgt_clk;
				if (lock) {
					/* Apply lock */
					cfg_clk->subsys_data->locked = true;
				} else {
					/* Release lock */
					cfg_clk->subsys_data->locked = false;
				}
			}

			/* No need to search further states */
			break;
		}
	}
}
#endif /* CONFIG_CLOCK_MANAGEMENT_RUNTIME */

/**
 * @brief Request a clock state
 *
 * Request a clock state. This request may apply to multiple clock domains,
 * and is defined in devicetree using the "clock-request-n" property. The
 * request is identified by its CLOCK_MANAGEMENT_STATE_<NAME> identifier,
 * derived from the "clock-request-names" property.
 * @param data Clock management data structure for the device
 * @param request Clock request identifier to apply
 * @return -EIO if configuration of a clock failed
 * @return -EINVAL if parameters are invalid
 * @return -ENOENT if @p request does not match any request defined for this
 *         consumer, or if no state satisfies all active requests for a
 *         clock domain
 * @return -EPERM if clock is not configurable
 * @return 0 on success
 */
int clock_management_request_state(const struct clock_management_data *data,
				   clock_request_t request)
{
	const struct clock_management_request *req = NULL;
	int8_t req_idx = CLOCK_MANAGEMENT_NO_REQUEST;
	int ret;

	if (!data) {
		return -EINVAL;
	}

	/* Find the request with this identifier */
	for (uint8_t i = 0; i < data->num_requests; i++) {
		if (data->clock_requests[i]->id == request) {
			req = data->clock_requests[i];
			req_idx = (int8_t)i;
			break;
		}
	}
	if (req == NULL) {
		/* No such request (it may have been skipped at build time) */
		return -ENOENT;
	}

	CLOCK_MGMT_LOCK();

#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
	if (*data->active_request != CLOCK_MANAGEMENT_NO_REQUEST) {
		if (data->clock_requests[*data->active_request]->locking) {
			clock_management_mod_locks(
				data->clock_requests[*data->active_request], false);
		}
		/* A request is already active, remove it first */
		clock_management_eval_request(data->clock_requests[*data->active_request], false);
		/* Apply new best state */
		ret = clock_management_best_states(data,
			data->clock_requests[*data->active_request], false);
		/*
		 * Clear active request, even if we failed to apply new state
		 * (we already cleared votes for it)
		 */
		*data->active_request = CLOCK_MANAGEMENT_NO_REQUEST;
		if (ret < 0) {
			goto out;
		}
	}
	/* Apply new request votes */
	clock_management_eval_request(req, true);
	ret = clock_management_best_states(data, req, true);
	if (ret < 0) {
		/* Request failed, remove its votes */
		clock_management_eval_request(req, false);
		goto out;
	}
	if (req->locking) {
		clock_management_mod_locks(req, true);
	}
	/* Record new request */
	*data->active_request = req_idx;
out:
#else
	/* Just apply new request, no voting occurs */
	ret = clock_management_best_states(data, req, true);
#endif
	CLOCK_MGMT_UNLOCK();
	return ret;
}

#define CLOCK_STATE_NAME(node)                                                 \
	CONCAT(clock_state_, DT_DEP_ORD(DT_PARENT(node)), _,                   \
	       DT_NODE_CHILD_IDX(node))

/* This macro gets settings for a specific clock within a state */
#define CLOCK_SETTINGS_GET(node, prop, idx)                                    \
	{                                                                      \
		.tgt_clk = CLOCK_DT_GET(DT_PHANDLE_BY_IDX(node, prop, idx)),   \
		.clock_config_data = Z_CLOCK_MANAGEMENT_CLK_DATA_GET(node, prop,     \
							       idx),           \
	}

/* This macro defines clock configuration data for a clock state */
#define CLOCK_STATE_DEFINE(node)                                               \
	IF_ENABLED(DT_NODE_HAS_PROP(node, clocks), (                           \
	DT_FOREACH_PROP_ELEM(node, clocks, Z_CLOCK_MANAGEMENT_CLK_DATA_DEFINE);))    \
	static const struct clock_output_state CLOCK_STATE_NAME(node) = {      \
		.num_clocks = DT_PROP_LEN_OR(node, clocks, 0),                 \
		.clock_settings = {                                            \
			DT_FOREACH_PROP_ELEM_SEP(node, clocks,                 \
						 CLOCK_SETTINGS_GET, (,))      \
		}, \
	};
/* This macro gets clock configuration data for a clock state */
#define CLOCK_STATE_GET(node) &CLOCK_STATE_NAME(node),

#define CLOCK_OUTPUT_LIST_START_NAME(inst)                                     \
	CONCAT(_clk_output_, DT_INST_DEP_ORD(inst), _list_start)

#define CLOCK_OUTPUT_LIST_END_NAME(inst)                                       \
	CONCAT(_clk_output_, DT_INST_DEP_ORD(inst), _list_end)

#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
#define CLOCK_OUTPUT_RUNTIME_DEFINE(inst)                                      \
	static struct clock_management_data *CONCAT(output_consumer, inst);    \
	extern struct clock_output CLOCK_OUTPUT_LIST_START_NAME(inst);         \
	extern struct clock_output CLOCK_OUTPUT_LIST_END_NAME(inst);

#define CLOCK_OUTPUT_RUNTIME_INIT(inst)                                        \
	.consumer = &CONCAT(output_consumer, inst),                            \
	.consumer_start = &CLOCK_OUTPUT_LIST_START_NAME(inst),                 \
	.consumer_end = &CLOCK_OUTPUT_LIST_END_NAME(inst),
#else
#define CLOCK_OUTPUT_RUNTIME_DEFINE(inst)
#define CLOCK_OUTPUT_RUNTIME_INIT(inst)
#endif

#define CLOCK_OUTPUT_DEFINE(inst)                                              \
	CLOCK_OUTPUT_RUNTIME_DEFINE(inst)                                      \
	static const struct clock_output_data                                  \
	CONCAT(clock_output_, DT_INST_DEP_ORD(inst)) = {                       \
		.parent = CLOCK_DT_GET(DT_INST_PARENT(inst)),                  \
		CLOCK_OUTPUT_RUNTIME_INIT(inst)                                \
	};                                                                     \
	LEAF_CLOCK_DT_INST_DEFINE(inst,                                        \
			     &CONCAT(clock_output_, DT_INST_DEP_ORD(inst)));

#define DT_DRV_COMPAT clock_output
DT_INST_FOREACH_STATUS_OKAY(CLOCK_OUTPUT_DEFINE)

#ifdef CONFIG_CLOCK_MANAGEMENT_RUNTIME
#define CLOCK_DOMAIN_RUNTIME_DEFINE(inst)                                      \
	static struct clock_management_data *CONCAT(domain_consumer, inst); \
	static uint8_t request_states_##inst[DT_INST_CHILD_NUM(inst) + 1];

#define CLOCK_DOMAIN_RUNTIME_INIT(inst)                                        \
	.consumer = &CONCAT(domain_consumer, inst),                            \
	.request_states = request_states_##inst,
#else
#define CLOCK_DOMAIN_RUNTIME_DEFINE(inst)
#define CLOCK_DOMAIN_RUNTIME_INIT(inst)
#endif


#define CLOCK_DOMAIN_DEFINE(inst)                                              \
	CLOCK_DOMAIN_RUNTIME_DEFINE(inst)                                      \
	DT_INST_CLOCK_STATE_SORTED_FOREACH(inst, CLOCK_STATE_DEFINE);          \
	static const struct clock_output_state *const                          \
	output_states_##inst[] = {                                             \
		DT_INST_CLOCK_STATE_SORTED_FOREACH(inst, CLOCK_STATE_GET)          \
	};                                                                     \
	static const struct clock_domain_data                                  \
	CONCAT(clock_output_, DT_INST_DEP_ORD(inst)) = {                       \
		.output_states = output_states_##inst,                         \
		.num_output_states = ARRAY_SIZE(output_states_##inst),       \
		CLOCK_DOMAIN_RUNTIME_INIT(inst)                                \
	};                                                                     \
	LEAF_CLOCK_DT_INST_DEFINE(inst,                                        \
			     &CONCAT(clock_output_, DT_INST_DEP_ORD(inst)));

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT clock_domain
DT_INST_FOREACH_STATUS_OKAY(CLOCK_DOMAIN_DEFINE)
