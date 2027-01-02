/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief SNMP (Simple Network Management Protocol) agent
 * @ingroup snmp
 */

#ifndef ZEPHYR_INCLUDE_NET_SNMP_H_
#define ZEPHYR_INCLUDE_NET_SNMP_H_

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/net/net_ip.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register MIB objects, answer SNMPv1 and SNMPv2c requests for them and send notifications
 * @defgroup snmp SNMP agent
 * @since 4.6
 * @version 0.2.0
 * @ingroup networking
 * @{
 */

/** UDP port notification receivers conventionally listen on. */
#define SNMP_TRAP_PORT 162

/** Protocol version of a message. */
enum snmp_version {
	/** SNMPv1, @rfc{1157}. */
	SNMP_VERSION_V1 = 0,
	/** SNMPv2c, @rfc{1901} and @rfc{3416}. */
	SNMP_VERSION_V2C = 1,
};

/** ASN.1 types a managed object can have. */
enum snmp_type {
	/** INTEGER, 32-bit signed. */
	SNMP_TYPE_INTEGER,
	/** OCTET STRING, arbitrary bytes. */
	SNMP_TYPE_OCTET_STRING,
	/** NULL, carries no value. Used in requests only. */
	SNMP_TYPE_NULL,
	/** OBJECT IDENTIFIER. */
	SNMP_TYPE_OID,
	/** IpAddress, four bytes in network order. */
	SNMP_TYPE_IPADDRESS,
	/** Counter32, monotonically increasing and wrapping. */
	SNMP_TYPE_COUNTER32,
	/** Gauge32, also used for Unsigned32. */
	SNMP_TYPE_GAUGE32,
	/** TimeTicks, hundredths of a second. */
	SNMP_TYPE_TIMETICKS,
	/** Counter64, SNMPv2c only. */
	SNMP_TYPE_COUNTER64,
};

/** Value of a managed object instance. */
struct snmp_value {
	/** Type that selects the union member. */
	enum snmp_type type;
	/** Value, in the member that @ref type selects. */
	union {
		/** @ref SNMP_TYPE_INTEGER */
		int32_t i32;
		/** @ref SNMP_TYPE_COUNTER32, @ref SNMP_TYPE_GAUGE32, @ref SNMP_TYPE_TIMETICKS */
		uint32_t u32;
		/** @ref SNMP_TYPE_COUNTER64 */
		uint64_t u64;
		/** @ref SNMP_TYPE_OCTET_STRING and @ref SNMP_TYPE_IPADDRESS */
		struct {
			/** Bytes of the string. Not NUL terminated. */
			const uint8_t *data;
			/** Number of bytes. */
			size_t len;
		} octets;
		/** @ref SNMP_TYPE_OID */
		struct {
			/** Sub-identifiers. */
			const uint32_t *arcs;
			/** Number of sub-identifiers. */
			size_t len;
		} oid;
	};
};

/** One variable binding: an instance identifier and its value. */
struct snmp_varbind {
	/** Instance identifier, the object identifier followed by its index or 0. */
	const uint32_t *oid;
	/** Number of sub-identifiers in @ref oid. */
	size_t oid_len;
	/** Value of the instance. */
	struct snmp_value value;
};

/** Phase of a SET request in which a setter is invoked. */
enum snmp_set_phase {
	/** Validate the value without changing anything. */
	SNMP_SET_CHECK,
	/** Apply a value that passed the check phase. */
	SNMP_SET_COMMIT,
};

/**
 * @brief Callback invoked once per existing table row.
 *
 * Called by a table's @ref snmp_table.foreach_row implementation. The row
 * handle is opaque to the agent and is only passed back to the same table's
 * callbacks.
 *
 * @param row Opaque handle of the row, as understood by the owning table.
 * @param user_data Pointer given to @ref snmp_table.foreach_row.
 */
typedef void (*snmp_row_cb_t)(void *row, void *user_data);

/**
 * @brief Row provider shared by all columns of one conceptual table.
 *
 * A table does not store rows. Each callback derives them on demand from the
 * data structure that owns them, for example the network interface list. The
 * agent walks the rows again on every request, so a row that appears or
 * disappears between two PDUs cannot corrupt a walk. All callbacks are
 * invoked from the agent's context and must not block for long.
 */
struct snmp_table {
	/**
	 * @brief Invoke @p cb for every row that currently exists.
	 *
	 * The order of invocation is irrelevant; the agent selects the
	 * lexicographically next row itself. A row handle passed to @p cb
	 * must stay valid until the current PDU has been answered.
	 *
	 * @param tbl The table being enumerated.
	 * @param cb Callback to invoke per row.
	 * @param user_data Passed unchanged to @p cb.
	 */
	void (*foreach_row)(const struct snmp_table *tbl, snmp_row_cb_t cb, void *user_data);

	/**
	 * @brief Encode the INDEX of a row as OID sub-identifiers.
	 *
	 * Produces the arcs that follow the column OID in an instance OID,
	 * for example a single arc holding ifIndex for ifTable.
	 *
	 * @param tbl The table the row belongs to.
	 * @param row Row handle obtained from @ref foreach_row.
	 * @param[out] arcs Buffer for the sub-identifiers.
	 * @param max_arcs Capacity of @p arcs in sub-identifiers.
	 *
	 * A row for which this returns an error, zero or more than
	 * @p max_arcs is skipped by GETNEXT and GETBULK.
	 *
	 * @return Number of sub-identifiers written, greater than zero and at
	 *         most @p max_arcs.
	 * @retval -EMSGSIZE @p max_arcs is too small for this table's index.
	 * @retval -ENOENT The row no longer exists.
	 */
	int (*row_index)(const struct snmp_table *tbl, void *row, uint32_t *arcs, size_t max_arcs);

	/**
	 * @brief Find the row identified by an exact INDEX.
	 *
	 * Used for GET and SET, where the instance OID names one row. The
	 * arcs are exactly the suffix following the column OID; a suffix
	 * with the wrong length or an unknown index yields no row.
	 *
	 * @param tbl The table to search.
	 * @param arcs Sub-identifiers following the column OID.
	 * @param len Number of sub-identifiers in @p arcs.
	 *
	 * @return Row handle, or NULL when no row has this index. A GET is
	 *         then answered with noSuchInstance, or with noSuchName in
	 *         version 1, and a SET of a writable column with noCreation.
	 */
	void *(*row_lookup)(const struct snmp_table *tbl, const uint32_t *arcs, size_t len);
};

/**
 * @brief One entry of the MIB registry.
 *
 * Entries are placed in an iterable section by SNMP_SCALAR_DEFINE() and
 * SNMP_COLUMN_DEFINE(); the agent never allocates them. An entry is either a
 * scalar object, whose only instance is @c oid.0, or one column of a table,
 * whose instances are @c oid followed by a row index. The section is not
 * ordered; the agent scans all entries on every GET, GETNEXT and GETBULK.
 * Two entries with the same OID are a configuration error, and so are two
 * of which the OID of one starts with the OID of the other.
 */
struct snmp_object {
	/** Object identifier of the scalar or column, without instance suffix. */
	const uint32_t *oid;
	/** Number of sub-identifiers in @ref oid. */
	uint8_t oid_len;
	/**
	 * Type of the object's instances, the SYNTAX of its definition: the
	 * type of the value that @ref get fills in and the only one that
	 * @ref set is invoked with.
	 */
	enum snmp_type syntax;
	/** Row provider for a column, or NULL for a scalar. */
	const struct snmp_table *table;

	/**
	 * @brief Read the value of one instance.
	 *
	 * For a scalar @p row is NULL. For a column it is the handle returned
	 * by @ref snmp_table.row_lookup or @ref snmp_table.foreach_row.
	 * Any buffer referenced from @p val must stay valid until the callback
	 * that produced it returns to the agent and the agent has encoded it,
	 * which happens before any other registry callback is invoked.
	 *
	 * @param obj The registry entry being read.
	 * @param row Row handle, or NULL for a scalar.
	 * @param[out] val Value. Its type is set to @ref syntax; the getter
	 *                 fills in the member that this type selects.
	 *
	 * @retval 0 Success.
	 * @retval -ENOENT No value for this instance, reported as noSuchInstance
	 *         to a version 2c GET and as noSuchName to a version 1 one;
	 *         GETNEXT and GETBULK skip the instance.
	 * @retval -EIO Value could not be retrieved, reported as genErr.
	 */
	int (*get)(const struct snmp_object *obj, void *row, struct snmp_value *val);

	/**
	 * @brief Write one instance, or NULL for a read-only object.
	 *
	 * A SET request is processed in two phases. First the callback is
	 * invoked with @ref SNMP_SET_CHECK for every binding of the request;
	 * it validates length and range and changes nothing. Only when every
	 * check succeeded is it invoked again with @ref SNMP_SET_COMMIT for
	 * each binding, in request order. The agent has already verified
	 * that the request may write and that the value is of the type in
	 * @ref syntax. A commit must not fail for a reason
	 * the check could have detected: nothing is rolled back, so a commit
	 * failure after another binding was committed is reported to the
	 * manager as undoFailed. A row that was there for the check and is
	 * gone for the commit is treated as a failed commit.
	 *
	 * The callback is not invoked for a row that does not exist: the
	 * SET is answered with noCreation, whatever length and range its
	 * value has.
	 *
	 * @param obj The registry entry being written.
	 * @param row Row handle, or NULL for a scalar.
	 * @param val Value to store. It and the buffers it references are
	 *            valid only until the callback returns.
	 * @param phase @ref SNMP_SET_CHECK or @ref SNMP_SET_COMMIT.
	 *
	 * @retval 0 Success.
	 * @retval -EMSGSIZE Value too long, reported as wrongLength.
	 * @retval -ERANGE Value outside the permitted range, reported as wrongValue.
	 * @retval -EACCES Instance is read-only, reported as notWritable.
	 * @retval -ENOENT Instance does not exist and cannot be created, reported
	 *         as noCreation.
	 * @retval -EBUSY Value conflicts with the object's current state, reported
	 *         as inconsistentValue.
	 * @retval -EIO Commit failed, reported as commitFailed or undoFailed.
	 */
	int (*set)(const struct snmp_object *obj, void *row, const struct snmp_value *val,
		   enum snmp_set_phase phase);

	/** Opaque pointer for the implementer, not interpreted by the agent. */
	void *user_data;
};

/** @cond INTERNAL_HIDDEN */
#define Z_SNMP_OBJECT_DEFINE(_name, _table, _syntax, _get, _set, _user_data, ...)                  \
	static const uint32_t _name##_oid[] = {__VA_ARGS__};                                       \
	const STRUCT_SECTION_ITERABLE(snmp_object, _name) = {                                      \
		.oid = _name##_oid,                                                                \
		.oid_len = ARRAY_SIZE(_name##_oid),                                                \
		.syntax = _syntax,                                                                 \
		.table = _table,                                                                   \
		.get = _get,                                                                       \
		.set = _set,                                                                       \
		.user_data = _user_data,                                                           \
	}
/** @endcond */

/**
 * @brief Define a scalar managed object.
 *
 * The object's only instance is the given OID followed by 0.
 *
 * @param _name C identifier of the registry entry, unique within the build.
 * @param _syntax Type of the object, see @ref snmp_object.syntax.
 * @param _get Getter callback, see @ref snmp_object.get.
 * @param _set Setter callback, or NULL for a read-only object.
 * @param _user_data Value stored in @ref snmp_object.user_data.
 * @param ... Sub-identifiers of the object, for example 1, 3, 6, 1, 2, 1, 1, 1.
 */
#define SNMP_SCALAR_DEFINE(_name, _syntax, _get, _set, _user_data, ...)                            \
	Z_SNMP_OBJECT_DEFINE(_name, NULL, _syntax, _get, _set, _user_data, __VA_ARGS__)

/**
 * @brief Define one column of a conceptual table.
 *
 * Instances are the given OID followed by the index of each row that the
 * table's row provider reports.
 *
 * @param _name C identifier of the registry entry, unique within the build.
 * @param _table The @ref snmp_table shared by all columns of this table.
 * @param _syntax Type of the column, see @ref snmp_object.syntax.
 * @param _get Getter callback, see @ref snmp_object.get.
 * @param _set Setter callback, or NULL for a read-only column.
 * @param _user_data Value stored in @ref snmp_object.user_data.
 * @param ... Sub-identifiers of the column, for example 1, 3, 6, 1, 2, 1, 2, 2, 1, 6.
 */
#define SNMP_COLUMN_DEFINE(_name, _table, _syntax, _get, _set, _user_data, ...)                    \
	Z_SNMP_OBJECT_DEFINE(_name, &(_table), _syntax, _get, _set, _user_data, __VA_ARGS__)

/**
 * @brief A row of sysORTable: a MIB module or capabilities statement the
 * agent supports.
 *
 * Rows are placed in an iterable section by SNMP_CAPABILITY_DEFINE() and
 * listed by the MIB-2 system group. sysORIndex is the position in the
 * section, sysORUpTime is zero since every row exists from the start.
 */
struct snmp_capability {
	/** Identifier of the MODULE-IDENTITY or AGENT-CAPABILITIES statement, sysORID. */
	const uint32_t *oid;
	/** Number of sub-identifiers in @ref oid. */
	uint8_t oid_len;
	/** Description of the module or statement, sysORDescr. */
	const char *descr;
};

/**
 * @brief Declare a MIB module or capabilities statement for sysORTable.
 *
 * @param _name C identifier of the entry, unique within the build.
 * @param _descr Description as a string literal, at most 255 ASCII characters.
 * @param ... Sub-identifiers of its identifier, for example 1, 3, 6, 1, 6, 3, 1.
 */
#define SNMP_CAPABILITY_DEFINE(_name, _descr, ...)                                                 \
	BUILD_ASSERT(sizeof(_descr) - 1U <= 255U, "Description longer than 255 characters");       \
	static const uint32_t _name##_oid[] = {__VA_ARGS__};                                       \
	const STRUCT_SECTION_ITERABLE(snmp_capability, _name) = {                                  \
		.oid = _name##_oid,                                                                \
		.oid_len = ARRAY_SIZE(_name##_oid),                                                \
		.descr = _descr,                                                                   \
	}

/**
 * @brief Compare two object identifiers lexicographically.
 *
 * A proper prefix sorts before any of its extensions, as SNMP requires.
 *
 * @param a First identifier.
 * @param a_len Number of sub-identifiers in @p a.
 * @param b Second identifier.
 * @param b_len Number of sub-identifiers in @p b.
 *
 * @return Negative when @p a sorts before @p b, zero when equal, positive otherwise.
 */
int snmp_oid_cmp(const uint32_t *a, size_t a_len, const uint32_t *b, size_t b_len);

/**
 * @brief Check whether an object identifier starts with a prefix.
 *
 * @param oid Identifier to test.
 * @param oid_len Number of sub-identifiers in @p oid.
 * @param prefix Prefix to look for.
 * @param prefix_len Number of sub-identifiers in @p prefix.
 *
 * @return true when the first @p prefix_len sub-identifiers of @p oid equal @p prefix.
 */
bool snmp_oid_has_prefix(const uint32_t *oid, size_t oid_len, const uint32_t *prefix,
			 size_t prefix_len);

/** Security name that may read every object. */
#define SNMP_SECURITY_NAME_READ "read"

/** Security name that may read and write every object. */
#define SNMP_SECURITY_NAME_WRITE "write"

/**
 * Longest security name, in bytes: the size of snmpCommunitySecurityName of
 * @rfc{3584} and of vacmSecurityName of @rfc{3415}.
 */
#define SNMP_SECURITY_NAME_MAX_LEN 32U

/**
 * @brief An address prefix: the addresses whose first @ref len bits are
 * those of the address.
 */
struct snmp_address_prefix {
	/** Address family, NET_AF_INET or NET_AF_INET6. */
	net_sa_family_t family;
	/**
	 * Length of the prefix in bits, at most 32 for IPv4 and 128 for IPv6.
	 * It is 0 only with the unspecified address, for every address of the
	 * family, or in an entry for notifications only, which does not use it.
	 */
	uint8_t len;
	/**
	 * UDP port of a notification receiver, in host byte order, or 0 for
	 * any. It is not used for a request, which uses @ref len instead.
	 */
	uint16_t port;
	/** Address, in the member that @ref family selects. */
	union {
		/** IPv4 address. */
		struct net_in_addr in;
		/** IPv6 address. */
		struct net_in6_addr in6;
	};
};

/**
 * @brief An entry of the community table.
 *
 * It maps a community string, received from one of the source addresses,
 * to a security name, and the security name, for a notification to the
 * address of one of the sources, to the community string, as an entry of the
 * snmpCommunityTable of @rfc{3584} does.
 */
struct snmp_community {
	/**
	 * Community string, NUL terminated. An empty one matches nothing.
	 */
	const char *name;
	/** Security name, 1 to SNMP_SECURITY_NAME_MAX_LEN bytes. */
	const char *security_name;
	/** Addresses of requests and of notification receivers, or NULL for any. */
	const struct snmp_address_prefix *sources;
	/** Number of prefixes in @ref sources, 0 with NULL only. */
	size_t source_count;
	/** Only for notifications: no request is accepted with this entry. */
	bool notify_only;
};

/**
 * @brief Set the community table.
 *
 * A request is processed on behalf of the security name of the first entry
 * whose community string is that of the request, whose sources contain the
 * address the request came from and that is not for notifications only. A
 * request that no entry matches is dropped. Unless snmp_agent_set_vacm() sets
 * a policy, SNMP_SECURITY_NAME_READ may read every object,
 * SNMP_SECURITY_NAME_WRITE may also write, and a request of another security
 * name is answered with authorizationError, unless it has no bindings.
 *
 * A notification to a receiver carries the community string of the first
 * entry with the security name of the receiver that has no sources or a
 * source whose address is that of the receiver and whose port, unless it is
 * 0, is the receiver's: as @rfc{3584} section 5.3 asks, the length of a
 * prefix is not used for a notification.
 *
 * Until the application sets a table, the agent uses two entries: one that
 * maps CONFIG_SNMP_COMMUNITY_WRITE to SNMP_SECURITY_NAME_WRITE, followed by
 * one that maps CONFIG_SNMP_COMMUNITY_READ to SNMP_SECURITY_NAME_READ.
 *
 * The table is not copied: it and what it points to must stay unchanged until
 * another table replaces it. The function can be called while the agent runs.
 * Later requests and notifications then use the new table, and a request in
 * progress or a notification that is being sent goes on with the table it
 * began with. The function returns once nothing uses the previous table any
 * more, which the application can then change or free, so that it can change
 * the table by switching between two. It must not be called from a callback of
 * the agent: a getter or setter of an object, or a storage callback. Called by
 * such a callback while a request is processed, it returns -EDEADLK. Called by
 * a storage callback during snmp_agent_start(), it is not detected and can
 * deadlock. Nor may it be called by a thread that holds a lock which such a
 * callback takes: the function waits for the request in progress, whose
 * callback waits for the lock.
 *
 * @param communities Table, or NULL to use the entries from Kconfig again.
 * @param count Number of entries in @p communities, 0 with NULL.
 *
 * @retval 0 Success.
 * @retval -EINVAL
 *     - @p communities is NULL and @p count is not 0.
 *     - The community string or the security name of an entry is NULL.
 *     - A security name is empty or longer than SNMP_SECURITY_NAME_MAX_LEN.
 *     - The sources of an entry are NULL while it has a source count, or not
 *       NULL while it has none.
 *     - The family of a source is not enabled, or its prefix is longer than
 *       the address.
 *     - A source has a length of 0 and an address other than the unspecified
 *       one, in an entry that is not for notifications only.
 * @retval -EDEADLK Called by a callback of the agent while a request is
 *         processed.
 */
int snmp_agent_set_communities(const struct snmp_community *communities, size_t count);

/** Security model of a principal, SnmpSecurityModel of @rfc{3411}. */
enum snmp_security_model {
	/** Every security model, in an access entry. */
	SNMP_SECURITY_MODEL_ANY = 0,
	/** The community-based security model of SNMPv1. */
	SNMP_SECURITY_MODEL_V1 = 1,
	/** The community-based security model of SNMPv2c. */
	SNMP_SECURITY_MODEL_V2C = 2,
};

/**
 * @brief A family of subtrees of a MIB view, an entry of the
 * vacmViewTreeFamilyTable of @rfc{3415}.
 *
 * An object identifier is in the family when it is at least as long as the
 * subtree and equals it in every sub-identifier that the mask does not
 * leave out.
 */
struct snmp_view_family {
	/** Subtree, or NULL with no sub-identifiers for every object. */
	const uint32_t *subtree;
	/** Number of sub-identifiers in @ref subtree, at most CONFIG_SNMP_OID_MAX_LEN. */
	uint8_t subtree_len;
	/** Number of bytes in @ref mask, at most 16. */
	uint8_t mask_len;
	/**
	 * Mask, a bit for each sub-identifier of @ref subtree from the most
	 * significant bit of the first byte on. A 0 bit leaves the
	 * sub-identifier out, a missing bit is 1. NULL for no mask.
	 */
	const uint8_t *mask;
	/** The family is excluded from the view rather than included. */
	bool excluded;
};

/**
 * @brief A MIB view: the families of subtrees of one view name.
 *
 * Of the families that contain an object identifier, the one with the
 * longest subtree decides whether the identifier is in the view, and of
 * those with subtrees of the same length the one whose subtree is
 * lexicographically greatest. An identifier in no family is not in the
 * view.
 */
struct snmp_view {
	/** View name, 1 to SNMP_SECURITY_NAME_MAX_LEN bytes. */
	const char *name;
	/** Families of the view. */
	const struct snmp_view_family *families;
	/** Number of entries in @ref families. */
	size_t family_count;
};

/** @brief The group of a principal, an entry of the vacmSecurityToGroupTable of @rfc{3415}. */
struct snmp_vacm_group {
	/** Group name, 1 to SNMP_SECURITY_NAME_MAX_LEN bytes. */
	const char *group_name;
	/** Security model, SNMP_SECURITY_MODEL_V1 or SNMP_SECURITY_MODEL_V2C. */
	enum snmp_security_model security_model;
	/** Security name, 1 to SNMP_SECURITY_NAME_MAX_LEN bytes. */
	const char *security_name;
};

/**
 * @brief The views of a group, an entry of the vacmAccessTable of @rfc{3415}.
 *
 * Initialize with a designated initializer: later releases may add members,
 * which then default to zero.
 */
struct snmp_vacm_access {
	/** Group name, 1 to SNMP_SECURITY_NAME_MAX_LEN bytes. */
	const char *group_name;
	/**
	 * Security model of the principals, or SNMP_SECURITY_MODEL_ANY. An
	 * entry of their own model comes before one for any model.
	 */
	enum snmp_security_model security_model;
	/** View of GET, GETNEXT and GETBULK, or NULL for none. */
	const char *read_view;
	/** View of SET, or NULL for none. */
	const char *write_view;
	/** View of the notifications to receivers of the group, or NULL for none. */
	const char *notify_view;
};

/** @brief A policy of view-based access control. */
struct snmp_vacm_config {
	/** Groups of the principals. */
	const struct snmp_vacm_group *groups;
	/** Number of entries in @ref groups. */
	size_t group_count;
	/** Views of the groups. */
	const struct snmp_vacm_access *access;
	/** Number of entries in @ref access. */
	size_t access_count;
	/** MIB views. */
	const struct snmp_view *views;
	/** Number of entries in @ref views. */
	size_t view_count;
};

#if defined(CONFIG_SNMP_VACM) || defined(__DOXYGEN__)
/**
 * @brief Set the policy of view-based access control.
 *
 * With a policy, the View-based Access Control Model of @rfc{3415} decides what
 * a request may access. The security model and the security name of a request
 * select its group, and the group selects the access entry for the security
 * model, whose read view applies to GET, GETNEXT and GETBULK and whose write
 * view to SET. A request whose group or access entry is missing, or whose entry
 * has no view for its operation, is answered with authorizationError, unless it
 * has no bindings. A GET of an instance outside the read view is answered with
 * noSuchInstance when the view has a potential instance of its object (the
 * instance 0 of a scalar, any instance of a column) and with noSuchObject
 * otherwise, GETNEXT and GETBULK leave such instances out, and a SET of an
 * instance outside the write view is answered with noAccess. A view name that
 * no view of the policy has is a view without objects.
 *
 * A notification is sent to a receiver only when the notify view of its
 * security model and security name contains the identifier of the
 * notification and the name of every binding the application passes, which
 * follows @rfc{3413,section-3.3} except that sysUpTime.0 and snmpTrapOID.0,
 * the bindings the agent adds, are not checked.
 *
 * Without a policy, SNMP_SECURITY_NAME_READ may read every object,
 * SNMP_SECURITY_NAME_WRITE may also write, other security names may do
 * neither, and every receiver gets every notification.
 *
 * The policy is not copied, and can be changed like the community table,
 * with the same restrictions on callbacks of the agent and on the locks they
 * take, see snmp_agent_set_communities().
 *
 * @param config Policy, or NULL for none.
 *
 * @retval 0 Success.
 * @retval -EINVAL
 *     - An array of @p config, or the families of a view, are NULL while
 *       their count is not 0.
 *     - A name is NULL, empty or longer than SNMP_SECURITY_NAME_MAX_LEN, other
 *       than the view name of an access entry, which may be NULL.
 *     - A group has another security model than SNMP_SECURITY_MODEL_V1 or
 *       SNMP_SECURITY_MODEL_V2C, or an access entry one that is unknown.
 *     - Two groups have the same security model and security name, two
 *       access entries the same group and security model, or two views the
 *       same name.
 *     - A view has two families of the same subtree, or a family whose
 *       subtree is NULL while it has sub-identifiers, that is longer than
 *       CONFIG_SNMP_OID_MAX_LEN, or whose mask is NULL while it has a
 *       length or is longer than 16 bytes.
 * @retval -EDEADLK Called by a callback of the agent while a request is
 *         processed.
 * @retval -ENOTSUP CONFIG_SNMP_VACM is not enabled.
 */
int snmp_agent_set_vacm(const struct snmp_vacm_config *config);
#else
static inline int snmp_agent_set_vacm(const struct snmp_vacm_config *config)
{
	ARG_UNUSED(config);

	return -ENOTSUP;
}
#endif /* CONFIG_SNMP_VACM */

/**
 * @brief Start the agent.
 *
 * Opens a UDP socket bound to CONFIG_SNMP_PORT on every enabled address
 * family. Requests are answered from the socket service thread.
 *
 * @retval 0 Success.
 * @retval -EALREADY The agent is already running.
 * @retval -ENODATA No engine identifier was set and none can be derived: the
 *         enterprise number is zero, or hwinfo has no device identifier or
 *         only a blank one.
 * @retval -errno
 *     - A socket call failed, with the errno it reported.
 *     - The sockets could not be registered with the socket service.
 */
int snmp_agent_start(void);

/**
 * @brief Stop the agent and close its sockets.
 *
 * It does not wait for a request that is being processed, which gets no
 * response, and it releases no table that the application set: the request,
 * snmp_agent_notify() and the agent once it is started again use it. To change
 * or free such a table, replace it first, see snmp_agent_set_communities().
 *
 * @retval 0 Success.
 * @retval -EALREADY The agent is not running.
 */
int snmp_agent_stop(void);

/**
 * @brief A receiver of notifications.
 *
 * Initialize with a designated initializer: later releases may add members,
 * which then default to zero.
 */
struct snmp_notification_target {
	/** Address and port of the receiver, usually SNMP_TRAP_PORT. */
	const struct net_sockaddr *addr;
	/** Size of @ref addr, at least that of the address of its family. */
	net_socklen_t addrlen;
	/** Message version to send to this receiver. */
	enum snmp_version version;
	/**
	 * Security name of the receiver, 1 to SNMP_SECURITY_NAME_MAX_LEN
	 * bytes, which selects the community string of the notifications in
	 * the community table.
	 */
	const char *security_name;
};

#if defined(CONFIG_SNMP_NOTIFICATIONS) || defined(__DOXYGEN__)
/**
 * @brief Set the receivers of notifications.
 *
 * The agent sends coldStart when it starts and authenticationFailure when
 * it drops a request that no entry of the community table matches (unknown
 * community, source address not allowed, or an entry for notifications
 * only), as long as snmpEnableAuthenTraps permits, to every receiver of the
 * table, and so does snmp_agent_notify(). Receivers that should see
 * coldStart must be set before snmp_agent_start(). Until the application
 * sets a table, there are no receivers.
 *
 * The table is not copied: it and what it points to must stay unchanged
 * until another table replaces it. The function can be called while the
 * agent runs. It returns once no notification uses the previous table any
 * more, which the application can then change or free.
 *
 * @param targets Table, or NULL for no receivers.
 * @param count Number of receivers in @p targets, 0 with NULL.
 *
 * @retval 0 Success.
 * @retval -EINVAL
 *     - @p targets is NULL and @p count is not 0.
 *     - The address or the security name of a receiver is NULL.
 *     - The address family of a receiver is not IPv4 or IPv6, or is not
 *       enabled.
 *     - The address of a receiver is shorter than its family requires.
 *     - The version of a receiver is unknown or not supported.
 *     - The security name of a receiver is empty or longer than
 *       SNMP_SECURITY_NAME_MAX_LEN.
 * @retval -ENOTSUP CONFIG_SNMP_NOTIFICATIONS is not enabled.
 */
int snmp_agent_set_notification_targets(const struct snmp_notification_target *targets,
					size_t count);

/**
 * @brief Send a notification to every receiver.
 *
 * The bindings are the instances named by the OBJECTS clause of the
 * NOTIFICATION-TYPE, in that order. Version 2c receivers get an
 * SNMPv2-Trap-PDU with sysUpTime.0, snmpTrapOID.0 and then the bindings.
 * Version 1 receivers get a Trap-PDU translated as @rfc{3584,section-3.2}
 * describes: a standard notification maps to its generic trap, with the
 * enterprise taken from a snmpTrapEnterprise.0 binding if there is one and
 * snmpTraps otherwise, any other to enterpriseSpecific with the enterprise
 * derived from the notification identifier, and the bindings follow
 * unchanged. A notification whose bindings carry a Counter64 value cannot be
 * expressed in version 1 and is not sent to those receivers. Nor is it sent
 * to a receiver for which the community table has no community string, or,
 * with a policy of view-based access control, to one whose notify view does
 * not contain it, see snmp_agent_set_vacm().
 *
 * The bindings are encoded before this function returns; the buffers they
 * reference need not outlive the call.
 *
 * @param notification Sub-identifiers of the NOTIFICATION-TYPE.
 * @param len Number of sub-identifiers, at least 2.
 * @param bindings Variable bindings to carry, or NULL when @p count is 0.
 * @param count Number of entries in @p bindings.
 *
 * @retval 0 Sent to every receiver that is not left out as described above,
 *         or there is no such receiver.
 * @retval -EINVAL
 *     - @p notification is NULL, cannot be encoded or has fewer than 2
 *       sub-identifiers.
 *     - @p bindings is NULL with a non-zero @p count.
 *     - A binding has no name, or a name or value that cannot be encoded.
 * @retval -EMSGSIZE The message does not fit CONFIG_SNMP_MAX_MSG_SIZE.
 * @retval -ENOTCONN The agent is not running, and a receiver is not left
 *         out.
 * @retval -ENOTSUP CONFIG_SNMP_NOTIFICATIONS is not enabled.
 * @retval -errno The first error a socket call reported.
 */
int snmp_agent_notify(const uint32_t *notification, size_t len, const struct snmp_varbind *bindings,
		      size_t count);
#else
static inline int
snmp_agent_set_notification_targets(const struct snmp_notification_target *targets, size_t count)
{
	ARG_UNUSED(targets);
	ARG_UNUSED(count);

	return -ENOTSUP;
}

static inline int snmp_agent_notify(const uint32_t *notification, size_t len,
				    const struct snmp_varbind *bindings, size_t count)
{
	ARG_UNUSED(notification);
	ARG_UNUSED(len);
	ARG_UNUSED(bindings);
	ARG_UNUSED(count);

	return -ENOTSUP;
}
#endif /* CONFIG_SNMP_NOTIFICATIONS */

/** Items the agent keeps in its @ref snmp_storage. */
enum snmp_storage_item {
	/** sysName, the string without NUL termination. */
	SNMP_STORAGE_SYS_NAME,
	/** sysContact, the string without NUL termination. */
	SNMP_STORAGE_SYS_CONTACT,
	/** sysLocation, the string without NUL termination. */
	SNMP_STORAGE_SYS_LOCATION,
	/** snmpEnableAuthenTraps, one byte holding 1 for enabled or 2 for disabled. */
	SNMP_STORAGE_AUTHEN_TRAPS,
	/** snmpEngineBoots, four bytes in network byte order. */
	SNMP_STORAGE_ENGINE_BOOTS,
};

/**
 * @brief Storage of the objects managers can change.
 *
 * The agent keeps no copy of these objects. It reads an item whenever it
 * needs the value, for every request that reads the object, and writes it
 * when a manager's SET or one of the application's setters changes it. An
 * item nothing is stored for has its initial value. One that cannot be
 * loaded, or whose stored value is not a value of its object, is an error:
 * a request that reads the object is answered with genErr, and no
 * authenticationFailure notification is sent while that is the case for
 * snmpEnableAuthenTraps.
 *
 * snmpEngineBoots, which managers cannot change, is the exception:
 * snmp_agent_start() loads, increments and stores it, and the agent keeps the
 * value while it runs. It is stored again should snmpEngineTime reach its
 * maximum. When it cannot be loaded or stored, it latches at its maximum as
 * @rfc{3414} requires.
 *
 * With CONFIG_SNMP_STORAGE_RAM the agent has a storage in RAM, which an
 * application replaces with its own to keep the values across resets or to
 * supply them from elsewhere. Both callbacks run in the caller's context, the
 * agent's for a request, and can be called from several threads at a time.
 */
struct snmp_storage {
	/**
	 * @brief Read an item.
	 *
	 * Called for every read, so a storage on a slow medium should cache
	 * the items.
	 *
	 * @param item Item to read.
	 * @param[out] buf Destination.
	 * @param size Size of @p buf in bytes.
	 *
	 * @return Number of bytes stored, zero for an empty value.
	 * @retval -ENOENT Nothing is stored for @p item; the initial value applies.
	 * @retval -EMSGSIZE The stored value is larger than @p size.
	 * @retval -errno The medium failed.
	 */
	int (*load)(enum snmp_storage_item item, void *buf, size_t size);

	/**
	 * @brief Write an item.
	 *
	 * A storage that keeps the values across resets returns only once the
	 * data survives one; verifying the write is the storage's business. A
	 * failed write is reported to the manager as commitFailed, or as
	 * undoFailed when another binding of the same request was already
	 * committed, and to the application as -EIO.
	 *
	 * @param item Item to write.
	 * @param data Bytes to store.
	 * @param len Number of bytes.
	 *
	 * @retval 0 Success.
	 * @retval -errno The value could not be stored.
	 */
	int (*store)(enum snmp_storage_item item, const void *data, size_t len);
};

/**
 * @brief Register the storage of the objects managers can change.
 *
 * The agent must be stopped. The storage is used from then on; a request
 * received before the stop, or a setter in another thread, can still use the
 * previous one. The structure must remain valid until it is unregistered.
 *
 * @param storage Storage callbacks, or NULL to unregister them. The agent
 *                then uses its storage in RAM again if
 *                CONFIG_SNMP_STORAGE_RAM is enabled, and has no storage
 *                otherwise.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p storage lacks a callback.
 * @retval -EBUSY The agent is running.
 */
int snmp_agent_set_storage(const struct snmp_storage *storage);

#if defined(CONFIG_SNMP_FRAMEWORK_MIB) || defined(__DOXYGEN__)
/**
 * @brief Set the identifier of the SNMP engine, snmpEngineID.
 *
 * The agent must be stopped; the identifier applies from the next
 * snmp_agent_start() on and is copied. Without one the agent derives an
 * identifier in the format of @rfc{3411}: CONFIG_SNMP_ENTERPRISE_NUMBER with
 * its first bit set, the format octet 5 and the device identifier that
 * hwinfo_get_device_id() reports.
 *
 * @param id Identifier, or NULL to let the agent derive one again.
 * @param len Number of bytes in @p id, ignored when @p id is NULL.
 *
 * @retval 0 Success.
 * @retval -EINVAL
 *     - @p len is shorter than 5 or longer than 32 bytes, the limits of
 *       @rfc{3411}.
 *     - @p id is all zeros or all 0xff.
 *     - @p id is the localEngineID of @rfc{5343}, 80000000 06 in hexadecimal.
 * @retval -EBUSY The agent is running.
 * @retval -ENOTSUP CONFIG_SNMP_FRAMEWORK_MIB is not enabled.
 */
int snmp_agent_set_engine_id(const uint8_t *id, size_t len);
#else
static inline int snmp_agent_set_engine_id(const uint8_t *id, size_t len)
{
	ARG_UNUSED(id);
	ARG_UNUSED(len);

	return -ENOTSUP;
}
#endif /* CONFIG_SNMP_FRAMEWORK_MIB */

/**
 * @brief Set the snmpEnableAuthenTraps value of the MIB-2 snmp group.
 *
 * The object records whether authenticationFailure notifications may be
 * generated. Managers can change it with SET. The value is kept in the
 * @ref snmp_storage.
 *
 * @param enabled true for enabled(1), false for disabled(2).
 *
 * @retval 0 Success.
 * @retval -EIO The storage could not store the value.
 */
int snmp_mib2_snmp_set_authen_traps(bool enabled);

#if defined(CONFIG_SNMP_MIB2_SYSTEM) || defined(__DOXYGEN__)
/**
 * @brief Set the sysDescr value of the MIB-2 system group.
 *
 * The string is copied. Until this is called the agent reports the description
 * of CONFIG_SNMP_SYS_DESCR.
 *
 * @param descr NUL terminated string of at most CONFIG_SNMP_SYS_STRING_MAX_LEN bytes.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p descr is NULL.
 * @retval -EMSGSIZE @p descr is too long.
 * @retval -ENOTSUP CONFIG_SNMP_MIB2_SYSTEM is not enabled.
 */
int snmp_mib2_system_set_descr(const char *descr);

/**
 * @brief Set the sysObjectID value of the MIB-2 system group.
 *
 * The identifier is copied. Until this is called the agent reports
 * 1.3.6.1.4.1 followed by CONFIG_SNMP_ENTERPRISE_NUMBER, or zeroDotZero when
 * that option is zero.
 *
 * @param arcs Sub-identifiers of the vendor's authoritative identification.
 * @param len Number of sub-identifiers.
 *
 * @retval 0 Success.
 * @retval -EINVAL
 *     - @p arcs is NULL.
 *     - @p len is smaller than 2.
 *     - The first two sub-identifiers cannot be encoded.
 * @retval -EMSGSIZE @p len exceeds CONFIG_SNMP_OID_MAX_LEN.
 * @retval -ENOTSUP CONFIG_SNMP_MIB2_SYSTEM is not enabled.
 */
int snmp_mib2_system_set_object_id(const uint32_t *arcs, size_t len);

/**
 * @brief Set the sysName value of the MIB-2 system group.
 *
 * @param name NUL terminated string of at most CONFIG_SNMP_SYS_STRING_MAX_LEN bytes.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p name is NULL.
 * @retval -EMSGSIZE @p name is too long.
 * @retval -EIO The @ref snmp_storage could not store the value.
 * @retval -ENOTSUP CONFIG_SNMP_MIB2_SYSTEM is not enabled.
 */
int snmp_mib2_system_set_name(const char *name);

/**
 * @brief Set the sysContact value of the MIB-2 system group.
 *
 * @param contact NUL terminated string of at most CONFIG_SNMP_SYS_STRING_MAX_LEN bytes.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p contact is NULL.
 * @retval -EMSGSIZE @p contact is too long.
 * @retval -EIO The @ref snmp_storage could not store the value.
 * @retval -ENOTSUP CONFIG_SNMP_MIB2_SYSTEM is not enabled.
 */
int snmp_mib2_system_set_contact(const char *contact);

/**
 * @brief Set the sysLocation value of the MIB-2 system group.
 *
 * @param location NUL terminated string of at most CONFIG_SNMP_SYS_STRING_MAX_LEN bytes.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p location is NULL.
 * @retval -EMSGSIZE @p location is too long.
 * @retval -EIO The @ref snmp_storage could not store the value.
 * @retval -ENOTSUP CONFIG_SNMP_MIB2_SYSTEM is not enabled.
 */
int snmp_mib2_system_set_location(const char *location);
#else
static inline int snmp_mib2_system_set_descr(const char *descr)
{
	ARG_UNUSED(descr);

	return -ENOTSUP;
}

static inline int snmp_mib2_system_set_object_id(const uint32_t *arcs, size_t len)
{
	ARG_UNUSED(arcs);
	ARG_UNUSED(len);

	return -ENOTSUP;
}

static inline int snmp_mib2_system_set_name(const char *name)
{
	ARG_UNUSED(name);

	return -ENOTSUP;
}

static inline int snmp_mib2_system_set_contact(const char *contact)
{
	ARG_UNUSED(contact);

	return -ENOTSUP;
}

static inline int snmp_mib2_system_set_location(const char *location)
{
	ARG_UNUSED(location);

	return -ENOTSUP;
}
#endif /* CONFIG_SNMP_MIB2_SYSTEM */

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_NET_SNMP_H_ */
