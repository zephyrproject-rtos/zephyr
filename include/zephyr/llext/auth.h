/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_LLEXT_AUTH_H
#define ZEPHYR_LLEXT_AUTH_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/uuid.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file
 * @brief Authenticated loading of linkable loadable extensions
 * @defgroup llext_auth_apis LLEXT authentication
 * @ingroup llext_apis
 * @since 4.6
 * @version 0.1.0
 *
 * With @kconfig{CONFIG_LLEXT_AUTH}, @ref llext_load only accepts extensions
 * wrapped in a signed MCUboot image, verified against the trust anchors of
 * the build-time Policy File (@kconfig{CONFIG_LLEXT_AUTH_POLICY_FILE}).
 * @{
 */

/**
 * @brief Result of an authenticated load or commit.
 *
 * New values are appended.
 */
enum llext_auth_outcome {
	/** Extension verified and accepted */
	LLEXT_AUTH_ACCEPTED = 0,
	/** Accepted with an overridden check (Permissive Mode only) */
	LLEXT_AUTH_PERMISSIVE_ACCEPT,
	/** Plain ELF accepted without verification (Permissive Mode only) */
	LLEXT_AUTH_UNSIGNED,
	/** Malformed image */
	LLEXT_AUTH_FORMAT,
	/** Image exceeds a configured size limit */
	LLEXT_AUTH_TOO_LARGE,
	/** Image hash does not match */
	LLEXT_AUTH_BAD_HASH,
	/** No trust anchor matches the image key hash */
	LLEXT_AUTH_NO_ANCHOR,
	/** Image algorithms do not match the selected anchor */
	LLEXT_AUTH_ALG_MISMATCH,
	/** Signature does not verify */
	LLEXT_AUTH_BAD_SIG,
	/** Image data changed after it was verified */
	LLEXT_AUTH_CHUNK_MISMATCH,
	/** Reserved or unknown protected TLV */
	LLEXT_AUTH_RESERVED_FIELD,
	/** Vendor UUID outside the anchor's namespace */
	LLEXT_AUTH_NAMESPACE,
	/** Security counter below the Security Floor */
	LLEXT_AUTH_BELOW_FLOOR,
	/** ABI version missing or incompatible */
	LLEXT_AUTH_ABI,
	/** Name already loaded with a different image */
	LLEXT_AUTH_NAME_BOUND,
	/** Name may not be bound by this image */
	LLEXT_AUTH_NAME_DENIED,
	/** Identity already loaded under another name */
	LLEXT_AUTH_IDENTITY_LOADED,
	/** Built-in symbol outside the allowed Import Groups */
	LLEXT_AUTH_IMPORT_DENIED,
	/** Symbol exported by more than one eligible extension */
	LLEXT_AUTH_LINK_AMBIGUOUS,
	/** Link failure, such as an unresolved symbol */
	LLEXT_AUTH_LINK,
	/** Loader read failure */
	LLEXT_AUTH_IO,
	/** Out of llext memory */
	LLEXT_AUTH_NO_MEM,
	/** Cryptographic operation failure */
	LLEXT_AUTH_CRYPTO,
	/** Security Floor storage failure */
	LLEXT_AUTH_STORAGE,
	/** Security Floor committed */
	LLEXT_AUTH_COMMITTED,
};

/** @brief Trust State of a loaded extension. */
enum llext_auth_trust {
	/** Loaded in Permissive Mode with a check overridden, or unsigned */
	LLEXT_AUTH_UNVERIFIED,
	/** Signature and policy fully verified */
	LLEXT_AUTH_VERIFIED,
};

/** @brief Extension identity: MCUboot vendor and class UUIDs. */
struct llext_auth_identity {
	/** Vendor UUID */
	uint8_t vid[UUID_SIZE];
	/** Class UUID */
	uint8_t cid[UUID_SIZE];
};

/** Size of @ref llext_auth_info.digest, the SHA-384 length */
#define LLEXT_AUTH_DIGEST_SIZE 48U

/** @brief Authentication record of an extension. */
struct llext_auth_info {
	/** Trust State */
	enum llext_auth_trust trust;
	/** Identity, claimed but not verified when @ref trust is UNVERIFIED */
	struct llext_auth_identity id;
	/** Security counter */
	uint32_t counter;
	/** ABI major version */
	uint16_t abi_major;
	/** ABI minor version */
	uint16_t abi_minor;
	/** Anchor index, or UINT8_MAX if none */
	uint8_t anchor;
	/** Length of @ref digest in bytes */
	uint8_t digest_len;
	/** Image hash */
	uint8_t digest[LLEXT_AUTH_DIGEST_SIZE];
};

/** @brief Event passed to each authentication event handler. */
struct llext_auth_event {
	/** Outcome */
	enum llext_auth_outcome outcome;
	/** First overridden check for PERMISSIVE_ACCEPT, else ACCEPTED */
	enum llext_auth_outcome overridden;
	/** The fields in @ref info come from a signature-verified image */
	bool verified;
	/** Extension name, valid during the call only */
	const char *name;
	/** Authentication record or NULL, valid during the call only */
	const struct llext_auth_info *info;
	/** Untrusted image key hash, set for NO_ANCHOR only */
	const uint8_t *keyhash;
};

/**
 * @brief Authentication event handler.
 *
 * Called synchronously with the llext lock held. A handler must not block
 * and must not load, unload or commit extensions.
 *
 * @param evt Event, valid during the call only.
 */
typedef void (*llext_auth_event_handler_t)(const struct llext_auth_event *evt);

/** @cond INTERNAL_HIDDEN */
struct llext_auth_event_handler {
	llext_auth_event_handler_t fn;
};
/** @endcond */

/**
 * @brief Define an authentication event handler.
 *
 * @param _name Handler object name.
 * @param _fn Function of type @ref llext_auth_event_handler_t.
 */
#define LLEXT_AUTH_EVENT_HANDLER_DEFINE(_name, _fn)                                                \
	static const STRUCT_SECTION_ITERABLE(llext_auth_event_handler, _name) = {.fn = (_fn)}

struct llext;

/**
 * @brief Find the verified extension with an identity.
 *
 * The pointer is valid until the extension is unloaded; the caller must
 * keep it loaded while using it.
 *
 * @param id Identity.
 *
 * @return The loaded VERIFIED extension with this identity, or NULL.
 */
struct llext *llext_by_identity(const struct llext_auth_identity *id);

/**
 * @brief Get the authentication record of an extension.
 *
 * @param ext Loaded extension.
 * @param info Destination.
 *
 * @retval 0 Success.
 * @retval -ENODATA The extension was loaded unsigned.
 */
int llext_auth_info_get(const struct llext *ext, struct llext_auth_info *info);

/**
 * @brief Get the name of a trust anchor.
 *
 * @param anchor Anchor index.
 *
 * @return Anchor name, or NULL if the index is out of range.
 */
const char *llext_auth_anchor_name(uint8_t anchor);

/**
 * @brief Get a printable name for an outcome.
 *
 * @param outcome Outcome.
 *
 * @return Outcome name.
 */
const char *llext_auth_outcome_str(enum llext_auth_outcome outcome);

/**
 * @brief Raise the Security Floor of an extension's identity to its counter.
 *
 * @param ext Loaded extension.
 *
 * @retval 0 Success, including when the floor already is at least the counter.
 * @retval -EPERM The extension is UNVERIFIED.
 * @retval -ENOTSUP The extension's anchor does not use @c ratchet: commit.
 * @retval -ENOSPC No free floor slot.
 * @retval -EIO Floor storage is corrupt or failed.
 */
int llext_auth_commit(const struct llext *ext);

/**
 * @brief Get the Security Floor of an identity.
 *
 * @param id Identity.
 * @param counter Destination.
 *
 * @retval 0 Success.
 * @retval -ENOENT No anchor covers the identity's vendor UUID.
 * @retval -EIO Floor storage is corrupt or failed.
 */
int llext_auth_floor_get(const struct llext_auth_identity *id, uint32_t *counter);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_LLEXT_AUTH_H */
