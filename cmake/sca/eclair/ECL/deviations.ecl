#
# Series 1.
#

-doc_begin="The @ character is not in the basic source character set. The
generated devicetree header has it in the replacement lists of the
*_FULL_NAME_UNQUOTED macros, which hold the name of a node to be turned into a
string, and GTEXT and GDATA have it in directives for the assembler. None of
these preprocessing tokens is converted to a token of C code, the case for which
the standard leaves the behavior defined."
-config=MC3A2.R1.3,reports+={safe, "any_area(^.*not in the standard character set.*$&&any_loc(file(^(.*/)?(zephyr/include/generated/zephyr/devicetree_generated|include/zephyr/toolchain/gcc)\\.h$)))"}
-doc_end

#
# Series 2.
#

-doc_begin="The compiler implementation guarantees that the unreachable code is removed.
Constant expressions and unreachable branches of if and switch statements are expected."
-config=MC3A2.R2.1,+reports={safe,"first_area(^.*has an invariantly.*$)"}
-config=MC3A2.R2.1,+reports={safe,"first_area(^.*incompatible with labeled statement$)"}
-doc_end

-doc_begin="Unreachability caused by a call to __builtin_unreachable() is deliberate and there is no risk of code being unexpectedly left out."
-config=MC3A2.R2.1,statements+={deliberate, "call(decl(name(__builtin_unreachable)))"}
-doc_end

-doc_begin="Pure declarations (i.e., declarations without initialization) are
not executable, and therefore it is safe for them to be unreachable."
-config=MC3A2.R2.1,ignored_stmts+={"any()", "pure_decl()"}
-doc_end

-doc_begin="Proving compliance with respect to Rule 2.2 is generally impossible:
see https://arxiv.org/abs/2212.13933 for details. Moreover, peer review gives us
confidence that no evidence of errors in the program's logic has been missed due
to undetected violations of Rule 2.2, if any. Testing on time behavior gives us
confidence on the fact that, should the program contain dead code that is not
removed by the compiler, the resulting slowdown is negligible."
-config=MC3A2.R2.2,reports+={disapplied,"any()"}
-doc_end

-doc_begin="Some labels are unused in certain build configurations, or are deliberately marked as unused, so that the compiler is entitled to remove them."
-config=MC3A2.R2.6,reports+={deliberate, "any_area(text(^.*__maybe_unused.*$))"}
-doc_end

#
# Series 3.
#

-doc_begin="Comments starting with '/*' and containing hyperlinks are safe as
they are not instances of commented-out code."
-config=MC3A2.R3.1,reports+={safe, "first_area(text(^.*https?://.*$))"}
-doc_end

-doc_begin="A '//' on a continuation line of a block comment annotates a usage
example in the API documentation, typically with the value that an expression
expands to. The comment is delimited by '/*' and '*/', so the sequence neither
starts a comment nor hides code."
-config=MC3A2.R3.1,reports+={safe, "first_area(^.*//.*$&&text(^\\s*\\*.*//.*$))"}
-doc_end

#
# Series 4.
#

-doc_begin="The headers of the C library and of the compiler declare identifiers
of the implementation, most of them in the reserved name space. Some differ from
an identifier of Zephyr only by underscores or by case. Zephyr cannot rename the
identifiers of the toolchain."
-config=MC3A2.D4.5,reports+={deliberate, "any_area(any_loc(file(kind(system||extern_c_system)||^/.*$)))"}
-doc_end

-doc_begin="Directive 4.6 is advisory and is not adopted by the project. The
basic numerical types are used throughout the code base where a specific width
and signedness is not required (for example return codes, counters, line
numbers and indices), and the rule cannot be satisfied at all for the basic
floating types (float, double and long double), for which the C standard
provides no width-and-signedness typedefs. Enforcing it would require
large-scale, churny changes to public APIs with no safety benefit, so the
directive is disapplied."
-config=MC3A2.D4.6,reports+={disapplied,"any()"}
-doc_end

-doc_begin="Directive 4.8 is advisory and is not adopted by the project. Public
headers deliberately define the layout of types that are part of the API even
though a given translation unit that includes the header may only handle
pointers to them. Hiding such a definition is a per-unit property that cannot be
satisfied for a shared header without splitting the API, so the directive is
disapplied."
-config=MC3A2.D4.8,reports+={disapplied,"any()"}
-doc_end

-doc_begin="The variadic helpers va_start() and va_end() are, by the definition
of <stdarg.h>, always used as a correctly nested pair within a single function;
the language guarantees the calling sequence. Reports that flag this pairing as
a resource-operation sequence are therefore deliberate and safe."
-config=MC3A2.D4.13,reports+={deliberate, "any_area(any_loc(any_exp(macro(^va_(start|end)$))))"}
-doc_end

-doc_begin="Files that are intended to be included more than once do not need to
conform to the directive."
-config=MC3A2.D4.10,reports+={safe, "first_area(text(^/\\* This file is intended to be included multiple times\\. \\*/$, begin-4))"}
-config=MC3A2.D4.10,reports+={safe, "first_area(text(^/\\* Generated file, do not edit! \\*/$, begin-3))"}
-config=MC3A2.D4.10,reports+={safe, "all_area(all_loc(file(^(.*/)?zephyr/include/generated/zephyr/autoconf\\.h$)))"}
-doc_end

-doc_begin="Including multiple times a .c file is safe because every function or data item
it defines would (in the common case) be already defined. Peer reviewed by the community."
-config=MC3A2.D4.10,reports+={safe, "all_area(all_loc(^.*\\.c$))"}
-doc_end

#
# Series 5.
#

-doc_begin="Macros expanding to their own identifier (e.g., \"#define x x\") are deliberate."
-config=MC3A2.R5.5,reports+={deliberate, "all_area(macro(same_id_body())||!macro(!same_id_body()))"}
-doc_end

-doc_begin="There is no clash between function like macros and not callable objects."
-config=MC3A2.R5.5,reports+={deliberate, "all_area(macro(function_like())||decl(any()))&&all_area(macro(any())||!decl(kind(function))&&!decl(__function_pointer_decls))"}
-doc_end

-doc_begin="The project intentionally reuses tag names in order to have identifiers matching the applicable external specifications as well as established internal conventions.
As there is little possibility for developer confusion not resulting into compilation errors, the risk of renaming outweighs the potential advantages of compliance."
-config=MC3A2.R5.7,reports+={deliberate,"any()"}
-doc_end

#
# Series 7.
#

-doc_begin="Allow pointers of non-character type as long as the pointee is
const-qualified."
-config=MC3A2.R7.4,same_pointee=false
-doc_end

-doc_begin="Z_ARGIFY() gives a cbprintf() or log argument the type it has after the
default conversions, so that a copy of it can be measured and stored in a package.
A string literal passed as argument, the format string included, is only read
through that copy."
-config=MC3A2.R7.4,reports+={safe,"any_area(any_loc(any_exp(macro(name(Z_ARGIFY)))))"}
-doc_end

-doc_begin="Z_LOG_MSG_STACK_CREATE() casts the format string to void * only to compare
it with NULL through is_null_no_warn(), which does not access the string."
-config=MC3A2.R7.4,reports+={safe,"any_area(any_loc(any_exp(macro(name(Z_LOG_MSG_STACK_CREATE)))))"}
-doc_end

#
# Series 8.
#

-doc_begin="Parameter name \"unused\" (with an optional numeric suffix) is deliberate and makes explicit the intention of not using such parameter within the function."
-config=MC3A2.R8.3,reports+={deliberate, "any_area(^.*parameter `unused[0-9]*'.*$)"}
-doc_end

-doc_begin="Declarations without definitions are allowed (specifically when the
definition is compiled-out or optimized-out by the compiler)"
-config=MC3A2.R8.6,reports+={deliberate, "first_area(^.*has no definition$)"}
-doc_end

-doc_begin="include/zephyr/arch/cache.h declares the cache functions that an
architecture provides, once for all architectures. An architecture may define
some of them as static inline functions in its own header, which is included
first, so the common declaration cannot carry the storage class."
-config=MC3A2.R8.8,reports+={deliberate, "any_area(any_loc(file(^(.*/)?include/zephyr/arch/cache\\.h$)))"}
-doc_end

-doc_begin="LOG_MODULE_REGISTER() and LOG_MODULE_DECLARE() define the pointers
to the log data of a module once per file, for every log call of the file. They
are used at file scope, however many functions of the file log a message."
-config=MC3A2.R8.9,reports+={deliberate, "any_area(any_loc(any_exp(macro(^Z_LOG_MODULE_DECLARE_LOCAL$))))"}
-doc_end

-doc_begin="The enumeration constant CBPRINTF_PACKAGE_ARG_TYPE_MAX is the
implicit upper bound of the argument-type enumeration, and the following
constant CBPRINTF_PACKAGE_ARG_TYPE_COUNT is deliberately defined to the same
value as a readable alias. The shared value is intentional."
-config=MC3A2.R8.12,reports+={deliberate,"any_area(entity(kind(enum_constant)&&name(CBPRINTF_PACKAGE_ARG_TYPE_MAX)))"}
-doc_end

-doc_begin="The POSIX headers declare functions with the signatures mandated by
the POSIX specification, which use the 'restrict' qualifier. Keeping the
qualifier is required for API conformance, so its use in these headers is
deliberate."
-config=MC3A2.R8.14,reports+={deliberate, "any_area(any_loc(file(^.*include/zephyr/posix/.*$)))"}
-doc_end

-doc_begin="zvfs_select() and zephyr_fwrite() implement select() and fwrite().
Their parameters keep the 'restrict' qualifier that POSIX and the C standard
give to the parameters of these functions, and the system call generator
repeats the declarations in the files it generates."
-config=MC3A2.R8.14,reports+={deliberate, "any_area(any_loc(file(^(.*/)?(include/zephyr/sys/(fdtable|libc-hooks)\\.h|lib/os/zvfs/zvfs_select\\.c|zephyr/include/generated/zephyr/syscalls/(fdtable|libc-hooks)\\.h|zephyr/include/generated/zephyr/syscalls/zvfs_select_mrsh\\.c)$)))"}
-doc_end

-doc_begin="The linker script defines the symbols that mark the bounds of the
regions and sections of the image, of the init levels, of the iterable sections
and of the application memory partitions. C code declares them as arrays of
unknown size: the number of elements between two of these symbols is only known
when the image is linked."
-config=MC3A2.R8.11,declarations+={deliberate, "^_.*_list_start$||^_.*_list_end$||^_.*_ext_end$||^__init_.*start$||^__init_end$||^z_data_smem_.*_(part|bss)_(start|size)$||^__app_shmem_regions_(start|end)$||^z_trampoline_stack_end$||loc(top(file(^(.*/)?include/zephyr/linker/(linker-defs|utils)\\.h$)))"}
-config=MC3A2.R8.11,reports+={deliberate, "any_area(any_loc(any_exp(macro(^(TYPE_SECTION_START_EXTERN|TYPE_SECTION_END_EXTERN|DEVICE_API_IS)$))))"
}
-doc_end

-doc_begin="Z_CONSTIFY, Z_CBPRINTF_ARG_SIZE, Z_CBPRINTF_STORE_ARG and
Z_LOG_LOCAL_ARG_CREATE copy an argument of a format string to a local variable
that takes the type of the argument. The macros accept arguments of any type, so
they cannot qualify the pointee of an argument that is a pointer, and they never
write through the copy."
-config=MC3A2.R8.13,reports+={deliberate, "any_area(any_loc(any_exp(macro(^(Z_CONSTIFY|Z_CBPRINTF_ARG_SIZE|Z_CBPRINTF_STORE_ARG|Z_LOG_LOCAL_ARG_CREATE)$))))"
}
-doc_end

-doc_begin="is_null_no_warn() compares a pointer with NULL where the compiler
would warn about a direct comparison. Its parameter is not a pointer to const on
purpose: GCC assumes that such a function reads the object and warns about the
use of an uninitialized object (-Wmaybe-uninitialized) when the caller passes
memory that it has not written yet."
-config=MC3A2.R8.13,reports+={deliberate, "any_area(^.*parameter definition .*p.* should be changed to .*const void\\*.*$&&any_loc(file(^(.*/)?include/zephyr/sys/util\\.h$)))"}
-doc_end

#
# Series 9.
#

-doc_begin="K_OBJ_TYPE_INITIALIZER() takes the permanent object ranges of an
object type as variable arguments, up to K_OBJ_TYPE_MAX_RANGES of them. The
ranges that are not given are zero-initialized on purpose: a stride of zero
marks the end of the ranges of the type."
-config=MC3A2.R9.3,reports+={deliberate, "any_area(any_loc(any_exp(macro(^K_OBJ_TYPE_INITIALIZER$))))"}
-doc_end

-doc_begin="The possibility of committing mistakes by specifying an explicit
dimension is higher than omitting the dimension."
-config=MC3A2.R9.5,reports+={deliberate, "any()"}
-doc_end

-doc_begin="cbvprintf_package() records each string argument in str_ptr_pos,
str_ptr_arg and str_ptr_prec at index s_idx and then increments s_idx. The loops
that read these arrays stop below s_idx, so every element they read was written
first. Initializing the arrays would add a store of all of them to every call."
-config=MC3A2.R9.1,reports+={safe, "any_area(^use of possibly uninitialized subscripted array.*$&&any_loc(file(^(.*/)?lib/os/cbprintf_packaged\\.c$)))"}
-doc_end

-doc_begin="In z_cbvprintf_impl() the pointers bps and bpe delimit the part of
the conversion buffer that a conversion wrote, and in zvfs_poll_internal() pev
follows the last event that was prepared, so only elements that were written are
read. Initializing these arrays would add a store of all of them to every call."
-config=MC3A2.R9.1,reports+={safe, "any_area(^address of uninitialized local variable .* is stored.*$&&any_loc(file(^(.*/)?lib/os/(cbprintf_complete|zvfs/zvfs_poll)\\.c$)))"}
-doc_end

#
# Series 10.
#

-doc_begin="The value-preserving conversions of integer constants are safe"
-config=MC3A2.R10.1,etypes={safe,"any()","preserved_integer_constant()"}
-config=MC3A2.R10.3,etypes={safe,"any()","preserved_integer_constant()"}
-config=MC3A2.R10.4,etypes={safe,"any()","preserved_integer_constant()||sibling(rhs,preserved_integer_constant())"}
-doc_end

-doc_begin="The likely() and unlikely() macros hand a truth value to the GCC builtin
__builtin_expect(), whose parameters are declared long.  The conversion from the
essentially Boolean argument to the essentially signed parameter is value-preserving,
and the result is immediately compared against 0, so no information is lost and the
intent of the rule is met."
-config=MC3A2.R10.3,reports+={deliberate,"any_area(any_loc(any_exp(macro(name(likely||unlikely)))))"}
-doc_end

-doc_begin="Shifting non-negative integers to the right is safe."
-config=MC3A2.R10.1,etypes+={safe,
  "stmt(node(binary_operator)&&operator(shr))",
  "src_expr(definitely_in(0..))"}
-doc_end

-doc_begin="Shifting non-negative integers to the left is safe if the result is
still non-negative."
-config=MC3A2.R10.1,etypes+={safe,
  "stmt(node(binary_operator)&&operator(shl)&&definitely_in(0..))",
  "src_expr(definitely_in(0..))"}
-doc_end

-doc_begin="Bitwise logical operations on non-negative integers are safe."
-config=MC3A2.R10.1,etypes+={safe,
  "stmt(node(binary_operator)&&operator(and||or||xor))",
  "src_expr(definitely_in(0..))"}
-doc_end

-doc_begin="The implicit conversion to Boolean for logical operator arguments is well known to all Zephyr developers to be a comparison with 0"
-config=MC3A2.R10.1,etypes+={safe, "stmt(operator(logical)||node(conditional_operator||binary_conditional_operator))", "dst_type(ebool||boolean)"}
-doc_end

-doc_begin="Zephyr only supports architectures where signed integers are
representend using two's complement and all the Xephyr developers are aware of
this."
-config=MC3A2.R10.1,etypes+={safe,
  "stmt(operator(and||or||xor||not||and_assign||or_assign||xor_assign))",
  "any()"}
-doc_end

-doc_begin="See Section \"4.5 Integers\" of \"GCC_MANUAL\", where it says that
\"Signed `>>' acts on negative numbers by sign extension. As an extension to the
C language, GCC does not use the latitude given in C99 and C11 only to treat
certain aspects of signed `<<' as undefined. However, -fsanitize=shift (and
-fsanitize=undefined) will diagnose such cases. They are also diagnosed where
constant expressions are required.\""
-config=MC3A2.R10.1,etypes+={safe,
  "stmt(operator(shl||shr||shl_assign||shr_assign))",
  "any()"}
-doc_end

#
# Series 11
#

-doc_begin="The conversion from a function pointer to an unsigned integer type or (void *) does not lose any information, provided that the target type has enough bits to store it."
-config=MC3A2.R11.1,casts+={safe,
  "from(type(canonical(__function_pointer_types)))
   &&to(type(canonical(builtin(unsigned)||builtin(unsigned long)||builtin(unsigned long long)||pointer(builtin(void)))))
   &&relation(definitely_preserves_value)"
}
-doc_end

-doc_begin="The conversion from a function pointer to a boolean has a well-known semantics that do not lead to unexpected behaviour."
-config=MC3A2.R11.1,casts+={safe,
  "from(type(canonical(__function_pointer_types)))
   &&kind(pointer_to_boolean)"
}
-doc_end

-doc_begin="The conversion from a pointer to an incomplete type to unsigned long does not lose any information, provided that the target type has enough bits to store it."
-config=MC3A2.R11.2,casts+={safe,
  "from(type(any()))
   &&to(type(canonical(builtin(unsigned long))))
   &&relation(definitely_preserves_value)"
}
-doc_end

-doc_begin="Conversions to object pointers that have a pointee type with a smaller (i.e., less strict) alignment requirement are safe."
-config=MC3A2.R11.3,casts+={safe,
  "!relation(more_aligned_pointee)"
}
-doc_end

-doc_begin="Z_CBPRINTF_STORE_ARG stores an argument of any type at its position
in the byte buffer of a cbprintf package, through a pointer to the type of the
argument. Z_CBPRINTF_PACK_ARG2 pads the position to the alignment that
Z_CBPRINTF_ALIGNMENT gives for the argument before it expands the macro, and the
buffer of a package is required to be aligned to CBPRINTF_PACKAGE_ALIGNMENT.
Where a target cannot rely on that, Z_CBPRINTF_VA_STACK_LL_DBL_MEMCPY selects a
copy by words instead."
-config=MC3A2.R11.3,reports+={deliberate, "any_area(any_loc(any_exp(macro(^Z_CBPRINTF_STORE_ARG$))))"
}
-doc_end

-doc_begin="CONTAINER_OF computes the address of a structure from the address of
one of its members, with arithmetic on a pointer to char. The result is the
address of an object of the target type, so it is aligned for that type.
CONTAINER_OF_VALIDATE checks at build time that the member has the type of the
pointer."
-config=MC3A2.R11.3,reports+={deliberate, "any_area(any_loc(any_exp(macro(^CONTAINER_OF$))))"
}
-doc_end

-doc_begin="Z_STACK_PTR_TO_FRAME reserves room for an initial stack frame below a
stack pointer and returns it with the type of the frame. The kernel aligns the
initial stack pointer of a thread to ARCH_STACK_PTR_ALIGN, which is at least the
alignment of the frame, and the size of the frame is a multiple of its alignment,
so the result is aligned for the frame."
-config=MC3A2.R11.3,reports+={deliberate, "any_area(any_loc(any_exp(macro(^Z_STACK_PTR_TO_FRAME$))))"
}
-doc_end

-doc_begin="Conversions from and to integral types are safe, in the assumption that the target type has enough bits to store the value.
See also Section \"4.7 Arrays and Pointers\" of \"GCC_MANUAL\""
-config=MC3A2.R11.6,casts+={safe,
    "(from(type(canonical(integral())))||to(type(canonical(integral()))))
     &&relation(definitely_preserves_value)"}
-doc_end

-doc_begin="The conversion from a pointer to a boolean has a well-known semantics that do not lead to unexpected behaviour."
-config=MC3A2.R11.6,casts+={safe,
  "from(type(canonical(__pointer_types)))
   &&kind(pointer_to_boolean)"
}
-doc_end

-doc_begin="The Z_ARGIFY macro deliberately relies on the constant 0 in the
'(0) ? 0 : (arg)' construct as a universal compatible-zero so that it yields an
rvalue of any argument type (integers, floating types, bitfields and opaque
struct pointers). When 'arg' has pointer type the 0 acts as a null pointer
constant; this is intentional and is required to keep the cbprintf argument
packaging type-generic."
-config=MC3A2.R11.9,reports+={deliberate, "any_area(any_loc(any_exp(macro(^Z_ARGIFY$))))"
}
-doc_end

-doc_begin="CONTAINER_OF_VALIDATE probes the type of a field using the
'((type *)0)->field' construct inside a BUILD_ASSERT. The null pointer constant
is never dereferenced at run time (the expression is only used by
__builtin_types_compatible_p / __typeof__ in an unevaluated context), so the use
of 0 as a null pointer constant is deliberate and safe."
-config=MC3A2.R11.9,reports+={deliberate, "any_area(any_loc(any_exp(macro(^CONTAINER_OF_VALIDATE$))))"
}
-doc_end

-doc_begin="K_MEM_VIRT_RAM_START expands to '((uint8_t *)CONFIG_KERNEL_VM_BASE)',
i.e. the configured base address of the kernel virtual memory region cast to a
pointer. On configurations where CONFIG_KERNEL_VM_BASE is 0 the integer constant
0 is treated as a null pointer constant, but here it denotes an address rather
than a null pointer; the value is deliberate. K_MEM_VIRT_RAM_END is defined in
terms of K_MEM_VIRT_RAM_START and is covered as well."
-config=MC3A2.R11.9,reports+={deliberate, "any_area(any_loc(any_exp(macro(^K_MEM_VIRT_RAM_START$))))"
}
-doc_end

#
# Series 12.
#

-doc_begin="Rule 12.1 is advisory and is not adopted by the project. The reports
are dominated by well-known precedence between the comparison/equality operators
and the logical && / || operators (e.g. 'a && b == c'), where adding parentheses
brings no clarity. The genuinely error-prone precedence cases (such as a bitwise
operator mixed with a comparison, or an assignment used as a condition) are
already diagnosed by the compiler through -Wparentheses with -Werror, so
disapplying the rule does not lose coverage of the dangerous cases."
-config=MC3A2.R12.1,reports+={disapplied,"any()"}
-doc_end

-doc_begin="The shift counts of the reciprocal macros in <zephyr/sys/div64.h> come
from __builtin_clz() and __builtin_ctz(), whose result range the tool does not
model. Z_DIV64_LOG2() counts the leading zeros of a 32-bit value that has bit 0
set, so it is in 0..31. Z_DIV64_ZEROS() counts the trailing zeros of a value that
has bit Z_DIV64_LOG2() set, so it is not above Z_DIV64_LOG2(), and
Z_DIV64_SHIFT(), their difference, is in 0..31 as well."
-config=MC3A2.R12.2,reports+={safe,"any_area(any_loc(any_exp(macro(name(Z_DIV64_LOG2||Z_DIV64_ZEROS||Z_DIV64_SHIFT)))))"}
-doc_end

-doc_begin="K_SPINLOCK and the iteration macros below expand to the header of a
for statement whose clauses have two things to do: release the lock and set the
flag that ends the block, or advance two objects that are kept in step, the
frame number and the page frame or the current and the next container. A for
clause holds one expression, so the comma operator joins them. Its operands are
assignments and calls whose values are not used."
-config=MC3A2.R12.3,reports+={deliberate, "any_area(any_loc(any_exp(macro(^(K_SPINLOCK|K_MEM_PAGE_FRAME_FOREACH|SYS_DLIST_FOR_EACH_CONTAINER_SAFE|Z_GENLIST_FOR_EACH_CONTAINER_SAFE)$))))"
}
-doc_end

#
# Series 13
#

-doc_begin="K_SYSCALL_VERIFY_MSG is a statement expression that logs a failed
check and evaluates to the result of the check. The increment operators belong
to the logging macros it expands, where each one is a statement of its own. The
tool reports them for the expression that contains the statement expression."
-config=MC3A2.R13.3,reports+={safe, "any_area(any_loc(any_exp(macro(^K_SYSCALL_VERIFY_MSG$))))"}
-doc_end

-doc_begin="All developers and reviewers can be safely assumed to be well aware
of the short-circuit evaluation strategy of such logical operators."
-config=MC3A2.R13.5,reports+={disapplied,"any()"}
-doc_end

-doc_begin="Anything, no matter how complicated, inside the BUILD_ASSERT macro is subject to a compile-time evaluation without relevant side effects."
-config=MC3A2.R13.6,reports+={safe,"any_area(any_loc(any_exp(macro(name(BUILD_ASSERT)))))"}
-config=B.UNEVALEFF,reports+={safe,"any_area(any_loc(any_exp(macro(name(BUILD_ASSERT)))))"}
-doc_end

#
# Series 14
#

-doc_begin="The severe restrictions imposed by this rule on the use of for
statements are not balanced by the presumed facilitation of the peer review
activity."
-config=MC3A2.R14.2,reports+={disapplied,"any()"}
-doc_end

-doc_begin="The Zephyr team relies on the fact that invariant conditions of 'if' statements and conditional operators are deliberate"
-config=MC3A2.R14.3,statements+={deliberate, "wrapped(any(),node(if_stmt||conditional_operator||binary_conditional_operator))" }
-doc_end

-doc_begin="Switches having a 'sizeof' operator as the condition are deliberate and have limited scope."
-config=MC3A2.R14.3,statements+={deliberate, "wrapped(any(),node(switch_stmt)&&child(cond, operator(sizeof)))" }
-doc_end

-doc_begin="A controlling expression of 'if' and iteration statements having integer, character or pointer type has a semantics that is well-known to all Zephyr developers."
-config=MC3A2.R14.4,etypes+={deliberate, "any()", "src_type(integer||character)||src_expr(type(desugar(pointer(any()))))"}
-doc_end

#
# Series 15.
#

-doc_begin="Z_CBPRINTF_PACK_ARG2 terminates its if ... else if chains with an else
clause that only holds a comment saying why no action is taken. A comment in a
macro definition is not part of the expansion, so the clause is reported as
having no effect at every use of the macro although it complies with the rule."
-config=MC3A2.R15.7,reports+={safe, "any_area(^.*has no effect.*$&&any_loc(any_exp(macro(^Z_CBPRINTF_PACK_ARG2$))))"}
-doc_end

-doc_begin="Z_LOG2 and Z_CBPRINTF_STATIC_PACKAGE_GENERIC enclose their body in
'do ... while (false)' so that they expand to one statement. The body runs once,
and its break statements leave it early when the message is filtered out or
cannot be built. There is no iteration that more than one of them could
terminate."
-config=MC3A2.R15.4,reports+={deliberate, "any_area(any_loc(any_exp(macro(^(Z_LOG2|Z_CBPRINTF_STATIC_PACKAGE_GENERIC)$))))"
}
-doc_end

#
# Series 16.
#

-doc_begin="Statements that change the control flow (i.e., break, continue, goto, return) and calls to functions that do not return the control back are \"allowed terminal statements\"."
-stmt_selector+={r16_3_allowed_terminal, "node(break_stmt||continue_stmt||goto_stmt||return_stmt)||call(property(noreturn))"}
-config=MC3A2.R16.3,terminals+={safe, "r16_3_allowed_terminal"}
-doc_end

-doc_begin="An if-else statement having both branches ending with an allowed terminal statement is itself an allowed terminal statement."
-stmt_selector+={r16_3_if, "node(if_stmt)&&(child(then,r16_3_allowed_terminal)||child(then,any_stmt(stmt,-1,r16_3_allowed_terminal)))"}
-stmt_selector+={r16_3_else, "node(if_stmt)&&(child(else,r16_3_allowed_terminal)||child(else,any_stmt(stmt,-1,r16_3_allowed_terminal)))"}
-stmt_selector+={r16_3_if_else, "r16_3_if&&r16_3_else"}
-config=MC3A2.R16.3,terminals+={safe, "r16_3_if_else"}
-doc_end

-doc_begin="An if-else statement having an always true condition and the true branch ending with an allowed terminal statement is itself an allowed terminal statement."
-stmt_selector+={r16_3_if_true, "r16_3_if&&child(cond,definitely_in(1..))"}
-config=MC3A2.R16.3,terminals+={safe, "r16_3_if_true"}
-doc_end

-doc_begin="A switch clause ending with a statement expression which, in turn, ends with an allowed terminal statement is safe."
-config=MC3A2.R16.3,terminals+={safe, "node(stmt_expr)&&child(stmt,node(compound_stmt)&&any_stmt(stmt,-1,r16_3_allowed_terminal||r16_3_if_else||r16_3_if_true))"}
-doc_end

-doc_begin="A switch clause ending with a do-while-false the body of which, in turn, ends with an allowed terminal statement is safe."
-config=MC3A2.R16.3,terminals+={safe, "node(do_stmt)&&child(cond,definitely_in(0))&&child(body,any_stmt(stmt,-1,r16_3_allowed_terminal||r16_3_if_else||r16_3_if_true))"}
-doc_end

-doc_begin="Switch clauses ending with pseudo-keyword \"fallthrough\" are
safe."
-config=MC3A2.R16.3,reports+={safe, "any_area(end_loc(any_exp(text(/fallthrough;/))))"}
-doc_end

-doc_begin="Switch clauses ending with an explicit comment indicating the fallthrough intention are safe."
-config=MC3A2.R16.3,reports+={safe, "any_area(end_loc(any_exp(text(^(?s).*/\\* [fF]all ?through\\.? \\*/.*$,0..2))))"}
-doc_end

-doc_begin="A switch clause that ends with one of the allowed terminal
statements (break, continue, goto, return, or a call to a no-return function;
see Rule 16.3) is well-formed even when that terminal is not an explicit break.
This covers the common return-per-case lookup idiom, where adding a break after
an unconditional return would only introduce unreachable code."
-config=MC3A2.R16.1,terminals+={safe, "r16_3_allowed_terminal"}
-config=MC3A2.R16.1,terminals+={safe, "r16_3_if_else"}
-config=MC3A2.R16.1,terminals+={safe, "r16_3_if_true"}
-doc_end

-doc_begin="Switch statements having a controlling expression of enum type deliberately do not have a default case: gcc -Wall enables -Wswitch which warns (and breaks the build as we use -Werror) if one of the enum labels is missing from the switch."
-config=MC3A2.R16.4,reports+={deliberate,"any_area(kind(context)&&^.* has no `default.*$&&stmt(node(switch_stmt)&&child(cond,skip(__non_syntactic_paren_stmts,ref(enum_underlying_type(any()))))))"}
-doc_end

-doc_begin="A switch statement with a single switch clause and no default label may be used in place of an equivalent if statement if it is considered to improve readability."
-config=MC3A2.R16.4,switch_clauses+={deliberate,"switch(1)&&default(0)"}
-doc_end

-doc_begin="A switch statement with a single switch clause and no default label may be used in place of an equivalent if statement if it is considered to improve readability."
-config=MC3A2.R16.6,switch_clauses+={deliberate, "default(0)"}
-doc_end

-doc_begin="The switch statements in the fnmatch helpers rangematch() and
fnmatchx() are controlled by the return value of rangematch()/rangematch_cc(),
which can only be one of RANGE_ERROR, RANGE_MATCH or RANGE_NOMATCH. All of
these values have a case label, so a default clause would be unreachable; its
omission is deliberate."
-config=MC3A2.R16.4,reports+={deliberate, "any_area(context(ancestor_or_self(name(rangematch||fnmatchx)&&kind(function))))"}
-doc_end

#
# Series 17.
#

-doc_begin="printf()-like functions are allowed to use the variadic features provided by stdarg.h."
-config=MC3A2.R17.1,reports+={deliberate,"any_area(^.*va_list.*$&&context(ancestor_or_self(^.*printk\\(.*\\)$)))"}
-config=MC3A2.R17.1,reports+={deliberate,"any_area(^.*va_list.*$&&context(ancestor_or_self(^.*printf\\(.*\\)$)))"}
-config=MC3A2.R17.1,macros+={hide , "^va_(arg|start|copy|end)$"}
-doc_end

-doc_begin="Not using the return value of a function does not endanger safety if it coincides with an actual argument."
-config=MC3A2.R17.7,calls+={safe, "any()", "decl(name(__builtin_memcpy||__builtin_memmove||__builtin_memset))"}
-doc_end

#
# Series 18.
#

-doc_begin="z_rb_foreach_next() indexes the iterator stack f->stack[], which
points to a fixed-size iter_stack[Z_MAX_RBTREE_DEPTH] array. The index f->top is
bounded by the depth of the tree, which never exceeds Z_MAX_RBTREE_DEPTH, so the
access stays within the array even though the static analyser cannot prove it."
-config=MC3A2.R18.1,reports+={safe, "any_area(^.*access of .*struct rbnode.*$&&any_loc(file(^(.*/)?lib/utils/rb\\.c$)))"}
-doc_end

-doc_begin="Iterating over an iterable linker section compares the iterator
against the section boundary markers (the generated _<type>_list_start and
_<type>_list_end symbols, as also produced by STRUCT_SECTION_FOREACH). The two
markers delimit a single contiguous array of objects, so the relational
comparison is well defined even though the static analyser treats the markers as
pointers into separate objects."
-config=MC3A2.R18.3,reports+={safe, "any_area(any_loc(any_exp(text(^.*_list_end.*$))))"}
-config=MC3A2.R18.3,reports+={safe, "any_area(any_loc(any_exp(macro(^TYPE_SECTION_FOREACH$))))"}
-doc_end

-doc_begin="Flexible array members are deliberately used and Zephyr developers are aware of the dangers related to them:
unexpected result when the structure is given as argument to a sizeof() operator and the truncation in assignment between structures."
-config=MC3A2.R18.7,reports+={deliberate, "any()"}
-doc_end

#
# Series 20.
#

-doc_begin="Code violating Rule 20.7 is safe when macro parameters are used: (1)
as function arguments; (2) as macro arguments; (3) as array indices; (4) as lhs
in assignments; (5) as initializers, possibly designated, in initializer lists;
(6) as the constant expression in a switch clause label."
-config=MC3A2.R20.7,expansion_context=
{safe, "context(__call_expr_arg_contexts)"},
{safe, "left_right(^[(,\\[]$,^[),\\]]$)"},
{safe, "context(skip(parent(__expr_non_syntactic_contexts), is(subscript)&&parent(node(array_subscript_expr))))"},
{safe, "context(skip(parent(__expr_non_syntactic_contexts), is(lhs)&&parent(stmt(operator(assign)))))"},
{safe, "context(skip(parent(__expr_non_syntactic_contexts), is(init)&&parent(node(init_list_expr||designated_init_expr))))"},
{safe, "context(skip(parent(__expr_non_syntactic_contexts), is(lower||upper)&&parent(node(case_stmt))))"}
-doc_end

-doc_begin="Z_IS_ENABLED3 selects the literal 0 or 1 that IS_ENABLED() expands to.
COND_CODE_1() and related macros paste that result to another token, so it cannot
be enclosed in parentheses, and a single integer literal poses no operator
precedence risk."
-config=MC3A2.R20.7,macros+={safe, "^Z_IS_ENABLED3$"}
-doc_end

-doc_begin="The following macros implement conditional expansion and iteration in
the preprocessor (COND_CODE_1(), FOR_EACH() and related). Their parameters are
arbitrary token sequences, such as code fragments, declarations or the names of
other macros, that are forwarded unchanged and are not necessarily expressions:
enclosing them in parentheses would change or break the expansion."
-config=MC3A2.R20.7,macros+={deliberate, "^(COND_CODE_[01]|Z_COND_CODE_[01]|__COND_CODE|__GET_ARG2_DEBRACKET)$"}
-config=MC3A2.R20.7,macros+={deliberate, "^(Z_GET_ARG_[0-9]+|UTIL_CHECK_N|NUM_VA_ARGS_LESS_1_IMPL|Z_BYPASS)$"}
-config=MC3A2.R20.7,macros+={deliberate, "^(Z_FOR_LOOP_[0-9]+|Z_FOR_EACH_ENGINE|Z_FOR_EACH_(IDX_|FIXED_ARG_)?EXEC|(Z_)?FOR_EACH_FIXED_ARG)$"}
-doc_end

-doc_begin="The fn argument of the devicetree FOREACH macros is the name of a
function-like macro that is invoked for each node, property or instance.
Enclosing it in parentheses would prevent its expansion."
-config=MC3A2.R20.7,macros+={deliberate, "^DT_.*FOREACH.*$"}
-doc_end

-doc_begin="Problems related to operator precedence can not occur if the expansion of the macro argument is surrounded by tokens '{', '}' and ';'."
-config=MC3A2.R20.7,expansion_context+={safe, "left_right(^[\\{;]$,^[;\\}]$)"}
-doc_end

-doc_begin="Uses of variadic macros that have one of their arguments defined as
a macro and used within the body for both ordinary parameter expansion and as an
operand to the # or ## operators have a behavior that is well-understood and
deliberate."
-config=MC3A2.R20.12,macros+={deliberate, "variadic()"}
-doc_end

-doc_begin="Uses of a macro parameter for ordinary expansion and as an operand
to the # or ## operators within the following macros are deliberate, to provide
useful diagnostic messages to the user."
-config=MC3A2.R20.12,macros+={deliberate, "name(__ASSERT||__ASSERT_NO_MSG||BUILD_ASSERT)"}
-doc_end

-doc_begin="The build system generates the marshalling function of a system call
in zephyr/syscalls/<name>_mrsh.c. The function calls the verification function
of the system call, so the file is included right after the definition of that
function."
-config=MC3A2.R20.1,headers+={deliberate, "^<zephyr/syscalls/.*_mrsh\\.c>$"}
-doc_end

-doc_begin="The build system generates the invocation functions of the system
calls that a header declares in zephyr/syscalls/<header>.h. They refer to the
declarations of the header, which includes the generated file at its end."
-config=MC3A2.R20.1,headers+={deliberate, "^<zephyr/syscalls/.*\\.h>$"}
-doc_end

#
# Series 21.
#


#
# Series 22.
#

-doc_begin="CONTAINER_OF computes the address of the structure that a FILE object
is a member of from the address of the FILE object. The conversion of the
pointer is reported, but the FILE object is not accessed through it."
-config=MC3A2.R22.5,reports+={safe, "any_area(any_loc(any_exp(macro(^CONTAINER_OF$))))"
}
-doc_end

-doc_begin="zvfs_fdopen() returns the address of an entry of the file descriptor
table as the stream, and zvfs_fileno() converts a stream back to find its file
descriptor. The conversion of the pointer is reported, but no FILE object is
accessed through it."
-config=MC3A2.R22.5,reports+={deliberate, "any_area(any_loc(file(^(.*/)?lib/os/zvfs/zvfs_fdtable\\.c$)))"}
-doc_end

#
# General
#

-doc_begin="do-while-[01] is a well recognized loop idiom by the Zephyr community."
-loop_idioms={do_stmt, "literal(0)||literal(1)"}
-doc_end
-doc_begin="while-[01] is a well recognized loop idiom by the Zephyr community."
-loop_idioms+={while_stmt, "literal(0)||literal(1)"}
-doc_end

#
# Developer confusion
#

-doc="Selection for reports that are fully contained in adopted code."
-report_selector+={adopted_report,"all_area(!kind(culprit||evidence)||all_loc(all_exp(adopted||pseudo)))"}

-doc_begin="Adopted code is not meant to be read, reviewed or modified by human
programmers:no developers' confusion is not possible. In addition, adopted code
is assumed to work as is. Reports that are fully contained in adopted code are
hidden/tagged with the 'adopted' tag."
-service_selector={developer_confusion_guidelines,"^(MC3A2\\.R2\\.1|MC3A2\\.R2\\.2|MC3A2\\.R2\\.3|MC3A2\\.R2\\.4|MC3A2\\.R2\\.5|MC3A2\\.R2\\.6|MC3A2\\.R2\\.7|MC3A2\\.R4\\.1|MC3A2\\.R5\\.3|MC3A2\\.R5\\.6|MC3A2\\.R5\\.7|MC3A2\\.R5\\.8|MC3A2\\.R5\\.9|MC3A2\\.R7\\.1|MC3A2\\.R7\\.2|MC3A2\\.R7\\.3|MC3A2\\.R8\\.7|MC3A2\\.R8\\.8|MC3A2\\.R8\\.9|MC3A2\\.R8\\.11|MC3A2\\.R8\\.12|MC3A2\\.R8\\.13|MC3A2\\.R9\\.3|MC3A2\\.R9\\.4|MC3A2\\.R9\\.5|MC3A2\\.R10\\.2|MC3A2\\.R10\\.5|MC3A2\\.R10\\.6|MC3A2\\.R10\\.7|MC3A2\\.R10\\.8|MC3A2\\.R11\\.9|MC3A2\\.R12\\.1|MC3A2\\.R12\\.3|MC3A2\\.R12\\.4|MC3A2\\.R13\\.5|MC3A2\\.R14\\.1|MC3A2\\.R14\\.2|MC3A2\\.R14\\.3|MC3A2\\.R15\\.1|MC3A2\\.R15\\.2|MC3A2\\.R15\\.3|MC3A2\\.R15\\.4|MC3A2\\.R15\\.5|MC3A2\\.R15\\.6|MC3A2\\.R15\\.7|MC3A2\\.R16\\.1|MC3A2\\.R16\\.2|MC3A2\\.R16\\.3|MC3A2\\.R16\\.4|MC3A2\\.R16\\.5|MC3A2\\.R16\\.6|MC3A2\\.R16\\.7|MC3A2\\.R17\\.7|MC3A2\\.R17\\.8|MC3A2\\.R18\\.4|MC3A2\\.R18\\.5)$"
}
-config=developer_confusion_guidelines,reports+={relied,adopted_report}
-doc_end
