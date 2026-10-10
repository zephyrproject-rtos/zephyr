/*
 * Copyright 2021 The Chromium OS Authors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/smf.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(smf);

/**
 * @brief Private structure (to this file) used to track state machine context.
 *        The structure is not used directly, but instead to cast the "internal"
 *        member of the smf_ctx structure.
 */
struct internal_ctx {
	bool new_state: 1;
	bool terminate: 1;
	bool is_exit: 1;
	bool handled: 1;
	bool is_entry: 1;
	bool transitioned: 1;
};

#ifdef CONFIG_SMF_INSTRUMENTATION
static inline void invoke_action_hook(struct smf_ctx *ctx, const struct smf_state *state,
				      enum smf_action_type type)
{
	if (ctx->hooks && ctx->hooks->on_action) {
		ctx->hooks->on_action(ctx, state, type);
	}
}

static inline void invoke_transition_hook(struct smf_ctx *ctx, const struct smf_state *source,
					  const struct smf_state *dest)
{
	if (ctx->hooks && ctx->hooks->on_transition) {
		ctx->hooks->on_transition(ctx, source, dest);
	}
}

static inline void invoke_error_hook(struct smf_ctx *ctx, int code)
{
	if (ctx->hooks && ctx->hooks->on_error) {
		ctx->hooks->on_error(ctx, code);
	}
}

#define INVOKE_ACTION_HOOK(ctx, state, type) invoke_action_hook(ctx, state, type)

#define INVOKE_TRANSITION_HOOK(ctx, source, dest) invoke_transition_hook(ctx, source, dest)

#define INVOKE_ERROR_HOOK(ctx, code) invoke_error_hook(ctx, code)

#else /* CONFIG_SMF_INSTRUMENTATION */

#define INVOKE_ACTION_HOOK(ctx, state, type)                                                       \
	do {                                                                                       \
	} while (false)

#define INVOKE_TRANSITION_HOOK(ctx, source, dest)                                                  \
	do {                                                                                       \
	} while (false)

#define INVOKE_ERROR_HOOK(ctx, code)                                                               \
	do {                                                                                       \
	} while (false)

#endif /* CONFIG_SMF_INSTRUMENTATION */

#ifdef CONFIG_SMF_ANCESTOR_SUPPORT
static bool is_descendant_of(const struct smf_state *test_state,
			     const struct smf_state *target_state)
{
	for (const struct smf_state *state = test_state; state != NULL; state = state->parent) {
		if (target_state == state) {
			return true;
		}
	}

	return false;
}

static const struct smf_state *get_child_of(const struct smf_state *states,
					    const struct smf_state *parent)
{
	const struct smf_state *state = states;

	while (state != NULL) {
		if (state->parent == parent) {
			return state;
		}

		state = state->parent;
	}

	return NULL;
}

/**
 * @brief Find the Least Common Ancestor (LCA) of two states,
 *	  that are not ancestors of one another.
 *
 * @param source transition source
 * @param dest transition destination
 * @return LCA state, or NULL if states have no LCA.
 */
static const struct smf_state *get_lca_of(const struct smf_state *source,
					  const struct smf_state *dest)
{
	for (const struct smf_state *ancestor = source->parent; ancestor != NULL;
	     ancestor = ancestor->parent) {
		/* First common ancestor */
		if (is_descendant_of(dest, ancestor)) {
			return ancestor;
		}
	}

	return NULL;
}

/**
 * @brief Executes the entry action of a state
 *
 * @param ctx State machine context
 * @param state State being entered
 * @return true if no more states should be entered: the action set terminate
 *         or started another transition, else false
 */
static bool smf_execute_entry_action(struct smf_ctx *const ctx, const struct smf_state *state)
{
	struct internal_ctx *const internal = (void *)&ctx->internal;
	/* Put back after the action, so an enclosing entry action still sees it */
	const bool outer = internal->transitioned;
	bool transitioned;

	/* Keep track of the executing entry action in case it calls smf_set_state() */
	ctx->executing = state;
	if (state->entry == NULL) {
		return false;
	}

	INVOKE_ACTION_HOOK(ctx, state, SMF_ACTION_ENTRY);
	internal->transitioned = false;
	internal->is_entry = true;
	state->entry(ctx);
	internal->is_entry = false;
	transitioned = internal->transitioned;
	internal->transitioned = outer || transitioned;

	if (internal->terminate || transitioned) {
		ctx->executing = ctx->current;
		return true;
	}

	return false;
}

/**
 * @brief Executes all entry actions from the direct child of topmost to the new state
 *
 * @param ctx State machine context
 * @param new_state State we are transitioning to
 * @param topmost State we are entering from. Its entry action is not executed
 * @return true if no more states should be entered: an entry action set
 *         terminate or started another transition, else false
 */
static bool smf_execute_all_entry_actions(struct smf_ctx *const ctx,
					  const struct smf_state *new_state,
					  const struct smf_state *topmost)
{
	if (new_state == topmost) {
		/* There are no child states, so do nothing */
		return false;
	}

	for (const struct smf_state *to_execute = get_child_of(new_state, topmost);
	     to_execute != NULL && to_execute != new_state;
	     to_execute = get_child_of(new_state, to_execute)) {
		/* Execute every entry action EXCEPT that of the topmost state */
		if (smf_execute_entry_action(ctx, to_execute)) {
			return true;
		}
	}

	/* and execute the new state entry action */
	if (smf_execute_entry_action(ctx, new_state)) {
		return true;
	}

	ctx->executing = ctx->current;

	return false;
}

/**
 * @brief Execute all ancestor run actions
 *
 * @param ctx State machine context
 * @param target The run actions of this target's ancestors are executed
 */
static void smf_execute_ancestor_run_actions(struct smf_ctx *const ctx)
{
	struct internal_ctx *const internal = (void *)&ctx->internal;
	/* Execute all run actions in reverse order */

	/* Return if the current state terminated */
	if (internal->terminate) {
		return;
	}

	/* The child state either transitioned or handled it. Either way, stop propagating. */
	if (internal->new_state || internal->handled) {
		return;
	}

	/* Try to run parent run actions */
	for (const struct smf_state *tmp_state = ctx->current->parent; tmp_state != NULL;
	     tmp_state = tmp_state->parent) {
		/* Keep track of where we are in case an ancestor calls smf_set_state()  */
		ctx->executing = tmp_state;
		/* Execute parent run action */
		if (tmp_state->run) {
			INVOKE_ACTION_HOOK(ctx, tmp_state, SMF_ACTION_RUN);
			enum smf_state_result rc = tmp_state->run(ctx);

			if (rc == SMF_EVENT_HANDLED) {
				internal->handled = true;
			}
			/* No need to continue if terminate was set */
			if (internal->terminate) {
				ctx->executing = ctx->current;
				return;
			}

			/* This state dealt with it. Stop propagating. */
			if (internal->new_state || internal->handled) {
				break;
			}
		}
	}

	/* All done executing the run actions */

	ctx->executing = ctx->current;
}

/**
 * @brief Executes all exit actions from a state to the direct child of topmost
 *
 * @param ctx State machine context
 * @param from First state to exit
 * @param topmost State we are exiting to. Its exit action is not executed
 * @return true if the state machine should terminate, else false
 */
static bool smf_execute_all_exit_actions(struct smf_ctx *const ctx, const struct smf_state *from,
					 const struct smf_state *topmost)
{
	struct internal_ctx *const internal = (void *)&ctx->internal;
	const struct smf_state *tmp_state = ctx->executing;

	for (const struct smf_state *to_execute = from; to_execute != NULL && to_execute != topmost;
	     to_execute = to_execute->parent) {
		if (to_execute->exit) {
			ctx->executing = to_execute;
			INVOKE_ACTION_HOOK(ctx, to_execute, SMF_ACTION_EXIT);
			to_execute->exit(ctx);

			/* No need to continue if terminate was set in the exit action */
			if (internal->terminate) {
				ctx->executing = tmp_state;
				return true;
			}
		}
	}

	ctx->executing = tmp_state;

	return false;
}
#endif /* CONFIG_SMF_ANCESTOR_SUPPORT */

/**
 * @brief Reset the internal state of the state machine back to default values.
 * Should be called on entry to smf_set_initial() and smf_set_state().
 *
 * @param ctx State machine context.
 */
static void smf_clear_internal_state(struct smf_ctx *const ctx)
{
	struct internal_ctx *const internal = (void *)&ctx->internal;

	internal->is_exit = false;
	internal->terminate = false;
	internal->handled = false;
	internal->new_state = false;
	internal->is_entry = false;
}

void smf_set_initial(struct smf_ctx *const ctx, const struct smf_state *init_state)
{
#ifdef CONFIG_SMF_INITIAL_TRANSITION
	/*
	 * The final target will be the deepest leaf state that
	 * the target contains. Set that as the real target.
	 */
	while (init_state->initial != NULL) {
		init_state = init_state->initial;
	}
#endif

	smf_clear_internal_state(ctx);
	ctx->current = init_state;
	ctx->previous = NULL;
	ctx->terminate_val = 0;

#ifdef CONFIG_SMF_INSTRUMENTATION
	ctx->hooks = NULL;
#endif /* CONFIG_SMF_INSTRUMENTATION */

#ifdef CONFIG_SMF_ANCESTOR_SUPPORT
	ctx->executing = init_state;
	/* topmost is the root ancestor of init_state, its parent == NULL */
	const struct smf_state *topmost = get_child_of(init_state, NULL);

	/* Execute topmost state entry action, since smf_execute_all_entry_actions()
	 * doesn't
	 */
	if (smf_execute_entry_action(ctx, topmost)) {
		/* No need to continue if terminate was set or a transition started */
		return;
	}
	ctx->executing = init_state;

	if (smf_execute_all_entry_actions(ctx, init_state, topmost)) {
		/* No need to continue if terminate was set or a transition started */
		return;
	}
#else
	/* execute entry action if it exists */
	if (init_state->entry) {
		INVOKE_ACTION_HOOK(ctx, init_state, SMF_ACTION_ENTRY);
		init_state->entry(ctx);
	}
#endif
}

void smf_set_state(struct smf_ctx *const ctx, const struct smf_state *new_state)
{
	struct internal_ctx *const internal = (void *)&ctx->internal;

	if (new_state == NULL) {
		LOG_ERR("new_state cannot be NULL");
		INVOKE_ERROR_HOOK(ctx, SMF_ERR_NULL_TRANSITION);
		return;
	}

	/*
	 * It does not make sense to call smf_set_state in an exit phase of a state
	 * since we are already in a transition; we would always ignore the
	 * intended state to transition into.
	 */
	if (internal->is_exit) {
		LOG_ERR("Calling %s from exit action", __func__);
		INVOKE_ERROR_HOOK(ctx, SMF_ERR_TRANSITION_IN_EXIT);
		return;
	}

#ifdef CONFIG_SMF_ANCESTOR_SUPPORT
	/* From an entry action, exit from the state being entered */
	const struct smf_state *from = internal->is_entry ? ctx->executing : ctx->current;
	const struct smf_state *self = (ctx->executing == new_state) ? new_state : NULL;
	const struct smf_state *topmost;

	internal->is_entry = false;
	internal->transitioned = true;

	if (ctx->executing != new_state && ctx->executing->parent == new_state->parent) {
		/* Optimize sibling transitions (different states under same parent) */
		topmost = ctx->executing->parent;
	} else if (is_descendant_of(ctx->executing, new_state)) {
		/* new state is a parent of where we are now*/
		topmost = new_state;
	} else if (is_descendant_of(new_state, ctx->executing)) {
		/* we are a parent of the new state */
		topmost = ctx->executing;
	} else {
		/* not directly related, find LCA */
		topmost = get_lca_of(ctx->executing, new_state);
	}

	internal->is_exit = true;
	internal->new_state = true;

	/* call all exit actions up to (but not including) the topmost */
	if (smf_execute_all_exit_actions(ctx, from, topmost)) {
		/* No need to continue if terminate was set in the exit action */
		return;
	}

	/* if self-transition, call the exit action */
	if ((self != NULL) && (self->exit)) {
		INVOKE_ACTION_HOOK(ctx, self, SMF_ACTION_EXIT);
		self->exit(ctx);

		/* No need to continue if terminate was set in the exit action */
		if (internal->terminate) {
			return;
		}
	}

	internal->is_exit = false;

#ifdef CONFIG_SMF_INITIAL_TRANSITION
	/*
	 * The final target will be the deepest leaf state that
	 * the target contains. Set that as the real target.
	 */
	while (new_state->initial != NULL) {
		new_state = new_state->initial;
	}
#endif

	/* update the state variables */
	ctx->previous = from;
	ctx->current = new_state;
	ctx->executing = new_state;

	INVOKE_TRANSITION_HOOK(ctx, ctx->previous, ctx->current);

	/* if self transition, call the entry action: after the update, as for any entry */
	if (self != NULL) {
		if (smf_execute_entry_action(ctx, self)) {
			/* No need to continue if terminate was set or a transition started */
			return;
		}
	}

	/* call all entry actions (except those of topmost) */
	if (smf_execute_all_entry_actions(ctx, new_state, topmost)) {
		/* No need to continue if terminate was set or a transition started */
		return;
	}
#else
	/* Flat state machines have a very simple transition: */
	if (ctx->current->exit) {
		internal->is_exit = true;
		INVOKE_ACTION_HOOK(ctx, ctx->current, SMF_ACTION_EXIT);
		ctx->current->exit(ctx);
		/* No need to continue if terminate was set in the exit action */
		if (internal->terminate) {
			return;
		}
		internal->is_exit = false;
	}
	/* update the state variables */
	ctx->previous = ctx->current;
	ctx->current = new_state;

	INVOKE_TRANSITION_HOOK(ctx, ctx->previous, ctx->current);

	if (ctx->current->entry) {
		INVOKE_ACTION_HOOK(ctx, ctx->current, SMF_ACTION_ENTRY);
		ctx->current->entry(ctx);
		/* No need to continue if terminate was set in the entry action */
		if (internal->terminate) {
			return;
		}
	}
#endif
}

void smf_set_terminate(struct smf_ctx *const ctx, int32_t val)
{
	struct internal_ctx *const internal = (void *)&ctx->internal;

	internal->terminate = true;
	ctx->terminate_val = val;
}

int32_t smf_run_state(struct smf_ctx *const ctx)
{
	struct internal_ctx *const internal = (void *)&ctx->internal;

	/* No need to continue if terminate was set */
	if (internal->terminate) {
		return ctx->terminate_val;
	}

	/* Executing a states run function could cause a transition, so clear the
	 * internal state to ensure that the transition is handled correctly.
	 */
	smf_clear_internal_state(ctx);

#ifdef CONFIG_SMF_ANCESTOR_SUPPORT
	ctx->executing = ctx->current;
	if (ctx->current->run) {
		INVOKE_ACTION_HOOK(ctx, ctx->current, SMF_ACTION_RUN);
		enum smf_state_result rc = ctx->current->run(ctx);

		if (rc == SMF_EVENT_HANDLED) {
			internal->handled = true;
		}
	}

	smf_execute_ancestor_run_actions(ctx);
#else
	if (ctx->current->run) {
		INVOKE_ACTION_HOOK(ctx, ctx->current, SMF_ACTION_RUN);
		ctx->current->run(ctx);
	}
#endif

	/* Return if the current state terminated */
	if (internal->terminate) {
		return ctx->terminate_val;
	}

	return 0;
}

#ifdef CONFIG_SMF_INSTRUMENTATION
void smf_set_hooks(struct smf_ctx *const ctx, const struct smf_hooks *hooks)
{
	ctx->hooks = hooks;
}
#endif /* CONFIG_SMF_INSTRUMENTATION */
