/* stdio.h */

/*
 * Copyright (c) 2014 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_LIB_LIBC_MINIMAL_INCLUDE_STDIO_H_
#define ZEPHYR_LIB_LIBC_MINIMAL_INCLUDE_STDIO_H_

#include <zephyr/toolchain.h>
#include <stdarg.h>     /* Needed to get definition of va_list */
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if !defined(__FILE_defined)
#define __FILE_defined
typedef int  FILE;
#endif

/** File position, as fgetpos() stores and fsetpos() takes it */
typedef long fpos_t;

#if !defined(EOF)
#define EOF  (-1)
#endif

#ifndef BUFSIZ
/** Size of the buffer setbuf() uses (ISO C) */
#define BUFSIZ 512
#endif

#ifndef FOPEN_MAX
/** Number of files that can be open at once (ISO C) */
#define FOPEN_MAX 32
#endif

#ifndef FILENAME_MAX
/** Size of an array of char that holds the longest file name (ISO C) */
#define FILENAME_MAX 256
#endif

#ifndef L_tmpnam
/** Size of an array of char that holds a name tmpnam() generates (ISO C) */
#define L_tmpnam 20
#endif

#ifndef TMP_MAX
/** Number of unique names tmpnam() can generate (ISO C) */
#define TMP_MAX 32
#endif

#define _IOFBF 0
#define _IOLBF 1
#define _IONBF 2

#define stdin  ((FILE *) 1)
#define stdout ((FILE *) 2)
#define stderr ((FILE *) 3)

#define SEEK_SET	0	/* Seek from beginning of file.  */
#define SEEK_CUR	1	/* Seek from current position.  */
#define SEEK_END	2	/* Seek from end of file.  */

/**
 * @brief Clear the end-of-file and error indicators of a stream.
 *
 * The minimal C library keeps no such indicators: the function does nothing.
 *
 * @param stream Stream.
 */
void clearerr(FILE *stream);
/**
 * @brief Test the end-of-file indicator of a stream.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param stream Stream.
 *
 * @return Nonzero if the indicator is set, 0 otherwise.
 */
int feof(FILE *stream);
/**
 * @brief Test the error indicator of a stream.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param stream Stream.
 *
 * @return Nonzero if the indicator is set, 0 otherwise.
 */
int ferror(FILE *stream);

int __printf_like(1, 2) printf(const char *ZRESTRICT format, ...);
int __printf_like(3, 4) snprintf(char *ZRESTRICT str, size_t len,
				 const char *ZRESTRICT format, ...);
int __printf_like(2, 3) sprintf(char *ZRESTRICT str,
				const char *ZRESTRICT format, ...);
int __printf_like(2, 3) fprintf(FILE *ZRESTRICT stream,
				const char *ZRESTRICT format, ...);
/**
 * @brief Read formatted input from stdin.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param format Format string.
 * @param ... Pointers to the objects to assign.
 *
 * @return Number of input items assigned, or EOF on an input failure before any conversion.
 */
int scanf(const char *ZRESTRICT format, ...);
/**
 * @brief Read formatted input from a stream.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param stream Stream.
 * @param format Format string.
 * @param ... Pointers to the objects to assign.
 *
 * @return Number of input items assigned, or EOF on an input failure before any conversion.
 */
int fscanf(FILE *ZRESTRICT stream, const char *ZRESTRICT format, ...);
/**
 * @brief Read formatted input from a string.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param str String to read from.
 * @param format Format string.
 * @param ... Pointers to the objects to assign.
 *
 * @return Number of input items assigned, or EOF on an input failure before any conversion.
 */
int sscanf(const char *ZRESTRICT str, const char *ZRESTRICT format, ...);

int __printf_like(1, 0) vprintf(const char *ZRESTRICT format, va_list list);
int __printf_like(3, 0) vsnprintf(char *ZRESTRICT str, size_t len,
				  const char *ZRESTRICT format,
				  va_list list);
int __printf_like(2, 0) vsprintf(char *ZRESTRICT str,
				 const char *ZRESTRICT format, va_list list);
int __printf_like(2, 0) vfprintf(FILE *ZRESTRICT stream,
				 const char *ZRESTRICT format,
				 va_list ap);
/**
 * @brief Read formatted input from stdin, with a va_list.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param format Format string.
 * @param ap Pointers to the objects to assign, as a va_list.
 *
 * @return Number of input items assigned, or EOF on an input failure before any conversion.
 */
int vscanf(const char *ZRESTRICT format, va_list ap);
/**
 * @brief Read formatted input from a stream, with a va_list.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param stream Stream.
 * @param format Format string.
 * @param ap Pointers to the objects to assign, as a va_list.
 *
 * @return Number of input items assigned, or EOF on an input failure before any conversion.
 */
int vfscanf(FILE *ZRESTRICT stream, const char *ZRESTRICT format, va_list ap);
/**
 * @brief Read formatted input from a string, with a va_list.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param str String to read from.
 * @param format Format string.
 * @param ap Pointers to the objects to assign, as a va_list.
 *
 * @return Number of input items assigned, or EOF on an input failure before any conversion.
 */
int vsscanf(const char *ZRESTRICT str, const char *ZRESTRICT format,
	    va_list ap);

void perror(const char *s);
int puts(const char *s);

/**
 * @brief Read a character from a stream.
 *
 * @param stream Stream.
 *
 * @return The character read, as an unsigned char converted to int, or EOF when none could be
 *         read. Always EOF without @kconfig{CONFIG_ZVFS}.
 */
int fgetc(FILE *stream);
/**
 * @brief Read a line from a stream.
 *
 * Reading stops after a newline, which is stored, or when no more characters can be read.
 *
 * @param s Buffer for the line, null-terminated on success.
 * @param n Size of @p s; at most @p n - 1 characters are read.
 * @param stream Stream.
 *
 * @return @p s, or NULL when an argument is invalid or no character could be read.
 */
char *fgets(char *ZRESTRICT s, int n, FILE *ZRESTRICT stream);
int fputc(int c, FILE *stream);
int fputs(const char *ZRESTRICT s, FILE *ZRESTRICT stream);
/**
 * @brief Read items from a stream.
 *
 * @param ptr Buffer for the items.
 * @param size Size of an item, in bytes.
 * @param nitems Number of items to read.
 * @param stream Stream.
 *
 * @return Number of complete items read. Always 0 without @kconfig{CONFIG_ZVFS}.
 */
size_t fread(void *ZRESTRICT ptr, size_t size, size_t nitems,
	     FILE *ZRESTRICT stream);
size_t fwrite(const void *ZRESTRICT ptr, size_t size, size_t nitems,
	      FILE *ZRESTRICT stream);
/**
 * @brief Push a character back onto a stream.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param c Character to push back.
 * @param stream Stream.
 *
 * @return @p c, or EOF on error.
 */
int ungetc(int c, FILE *stream);
/** Read a character from a stream; same as fgetc() */
#define getc(stream) fgetc(stream)
/** Read a character from stdin */
#define getchar() getc(stdin)

/**
 * @brief Read a line from stdin.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param s Buffer for the line.
 *
 * @return @p s, or NULL on error.
 */
char *gets(char *s);

int remove(const char *path);
/**
 * @brief Rename a file.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param old_path Current path of the file.
 * @param new_path New path of the file.
 *
 * @return 0 on success, nonzero on error.
 */
int rename(const char *old_path, const char *new_path);
#define putc(c, stream) fputc(c, stream)
#define putchar(c) putc(c, stdout)

/**
 * @brief Open a file as a stream.
 *
 * Provided with @kconfig{CONFIG_COMMON_LIBC_FOPEN}.
 *
 * @param name Path of the file.
 * @param mode Mode string: "r", "w" or "a", then any of '+', 'x', 'b' and 't'.
 *
 * @return The stream, or NULL on error (errno is set): EINVAL for an invalid @p mode.
 */
FILE *fopen(const char *name, const char *mode);
/**
 * @brief Close the file descriptor of a stream and open a file as fopen() does.
 *
 * Provided with @kconfig{CONFIG_COMMON_LIBC_FOPEN}.
 *
 * @param filename Path of the file.
 * @param mode Mode string, as for fopen().
 * @param stream Stream whose file descriptor is closed, or NULL.
 *
 * @return The stream fopen() opened, or NULL on error (errno is set): ENOTSUP when
 *         @p filename is NULL.
 */
FILE *freopen(const char *ZRESTRICT filename, const char *ZRESTRICT mode,
	      FILE *ZRESTRICT stream);
/**
 * @brief Create a temporary file.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @return The stream of the file, or NULL on error.
 */
FILE *tmpfile(void);
/**
 * @brief Generate a unique file name.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param s Buffer of at least L_tmpnam characters for the name, or NULL.
 *
 * @return The name, or NULL when none could be generated.
 */
char *tmpnam(char *s);
/**
 * @brief Close a stream and its file descriptor.
 *
 * Provided with @kconfig{CONFIG_COMMON_LIBC_FCLOSE}.
 *
 * @param stream Stream.
 *
 * @return 0 on success, or EOF when @p stream is NULL, has no file descriptor, or the
 *         descriptor could not be closed.
 */
int fclose(FILE *stream);
/**
 * @brief Flush a stream.
 *
 * The minimal C library does not buffer output: the function does nothing.
 *
 * @param stream Stream.
 *
 * @return 0.
 */
int fflush(FILE *stream);
/**
 * @brief Get the file position of a stream.
 *
 * @param stream Stream.
 * @param pos Where to store the position.
 *
 * @return 0 on success, or -1 on error (errno is set).
 */
int fgetpos(FILE *ZRESTRICT stream, fpos_t *ZRESTRICT pos);
/**
 * @brief Set the file position of a stream.
 *
 * @param stream Stream.
 * @param offset Offset from @p whence, in bytes.
 * @param whence SEEK_SET, SEEK_CUR or SEEK_END.
 *
 * @return 0 on success, or -1 on error (errno is set). Always -1 without @kconfig{CONFIG_ZVFS}.
 */
int fseek(FILE *stream, long offset, int whence);
/**
 * @brief Set the file position of a stream to one fgetpos() stored.
 *
 * @param stream Stream.
 * @param pos Position to set.
 *
 * @return 0 on success, or -1 on error (errno is set).
 */
int fsetpos(FILE *stream, const fpos_t *pos);
/**
 * @brief Get the file position of a stream.
 *
 * @param stream Stream.
 *
 * @return The position, in bytes from the start of the file, or -1 on error (errno is set).
 *         Always -1 without @kconfig{CONFIG_ZVFS}.
 */
long ftell(FILE *stream);
/**
 * @brief Set the file position of a stream to the start of the file.
 *
 * @param stream Stream.
 */
void rewind(FILE *stream);
/**
 * @brief Set the buffer of a stream.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param stream Stream.
 * @param buf Buffer of BUFSIZ characters, or NULL for an unbuffered stream.
 */
void setbuf(FILE *ZRESTRICT stream, char *ZRESTRICT buf);
/**
 * @brief Set the buffer and buffering mode of a stream.
 *
 * Declared only: the minimal C library does not implement it.
 *
 * @param stream Stream.
 * @param buf Buffer, or NULL.
 * @param mode _IOFBF, _IOLBF or _IONBF.
 * @param size Size of @p buf, in bytes.
 *
 * @return 0 on success, nonzero on error.
 */
int setvbuf(FILE *ZRESTRICT stream, char *ZRESTRICT buf, int mode, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_LIB_LIBC_MINIMAL_INCLUDE_STDIO_H_ */
