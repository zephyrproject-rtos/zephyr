/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Message display structures (<fmtmsg.h>)
 *
 * @see <a href="https://pubs.opengroup.org/onlinepubs/9699919799/basedefs/fmtmsg.h.html">
 *      POSIX.1-2017 &lt;fmtmsg.h&gt;</a>
 */

#ifndef ZEPHYR_INCLUDE_POSIX_FMTMSG_H_
#define ZEPHYR_INCLUDE_POSIX_FMTMSG_H_

#ifdef __cplusplus
extern "C" {
#endif

/** @name Major classification: the source of the condition */
/**@{*/
#define MM_HARD  0x001L /**< Hardware. */
#define MM_SOFT  0x002L /**< Software. */
#define MM_FIRM  0x004L /**< Firmware. */
/**@}*/

/** @name Message source subclassification */
/**@{*/
#define MM_APPL  0x008L /**< Application. */
#define MM_UTIL  0x010L /**< Utility. */
#define MM_OPSYS 0x020L /**< Operating system. */
/**@}*/

/** @name Status subclassification */
/**@{*/
#define MM_RECOVER 0x040L /**< Recoverable. */
#define MM_NRECOV  0x080L /**< Non-recoverable. */
/**@}*/

/** @name Display subclassification */
/**@{*/
#define MM_PRINT   0x100L /**< Display the message on the standard error stream. */
#define MM_CONSOLE 0x200L /**< Display the message on the system console. */
/**@}*/

/** @brief No classification. */
#define MM_NULLMC 0L

/** @name Severity */
/**@{*/
#define MM_NOSEV   0 /**< No severity level provided. */
#define MM_HALT    1 /**< A severe fault; the application has halted. */
#define MM_ERROR   2 /**< A fault; the application may recover. */
#define MM_WARNING 3 /**< An unusual condition that might be a problem. */
#define MM_INFO    4 /**< Information about a condition that is not an error. */
/**@}*/

/** @name Null values for the string arguments */
/**@{*/
#define MM_NULLLBL ((char *)0) /**< No label. */
#define MM_NULLSEV 0           /**< No severity. */
#define MM_NULLTXT ((char *)0) /**< No text. */
#define MM_NULLACT ((char *)0) /**< No action. */
#define MM_NULLTAG ((char *)0) /**< No tag. */
/**@}*/

/** @name Return values */
/**@{*/
#define MM_OK    0  /**< The function succeeded. */
#define MM_NOTOK -1 /**< The function failed completely. */
#define MM_NOMSG 1  /**< The message could not be displayed on the standard error stream. */
#define MM_NOCON 4  /**< The message could not be displayed on the console. */
/**@}*/

/**
 * @brief Display a message in the standard format.
 *
 * @param classification Source, status and display classification, or @ref MM_NULLMC.
 * @param label          Message source, "UX:cat" for example, or @ref MM_NULLLBL.
 * @param severity       One of @ref MM_HALT, @ref MM_ERROR, @ref MM_WARNING, @ref MM_INFO or
 *                       @ref MM_NOSEV.
 * @param text           The condition, or @ref MM_NULLTXT.
 * @param action         What to do about it, printed after "TO FIX:", or @ref MM_NULLACT.
 * @param tag            Where to find more, "UX:cat:001" for example, or @ref MM_NULLTAG.
 * @return @ref MM_OK, @ref MM_NOTOK, @ref MM_NOMSG or @ref MM_NOCON.
 * @see https://pubs.opengroup.org/onlinepubs/9699919799/functions/fmtmsg.html
 */
int fmtmsg(long classification, const char *label, int severity, const char *text,
	   const char *action, const char *tag);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_POSIX_FMTMSG_H_ */
