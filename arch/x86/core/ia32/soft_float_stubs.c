/*
 * Copyright (c) 2021 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/toolchain.h>

/**
 * @file
 * @brief Provide soft float function stubs for long double operations.
 *
 * GCC soft float does not support long double so these need to be
 * stubbed out.
 *
 * The function names come from the GCC public documentation.
 */

/* Only compiler-generated code calls these functions: no header declares them */
void __addtf3(long double a, long double b);
void __addxf3(long double a, long double b);
void __subtf3(long double a, long double b);
void __subxf3(long double a, long double b);
void __multf3(long double a, long double b);
void __mulxf3(long double a, long double b);
void __divtf3(long double a, long double b);
void __divxf3(long double a, long double b);
void __negtf2(long double a);
void __negxf2(long double a);
void __extendsftf2(float a);
void __extendsfxf2(float a);
void __extenddftf2(double a);
void __extenddfxf2(double a);
void __truncxfdf2(long double a);
void __trunctfdf2(long double a);
void __truncxfsf2(long double a);
void __trunctfsf2(long double a);
void __fixtfsi(long double a);
void __fixxfsi(long double a);
void __fixtfdi(long double a);
void __fixxfdi(long double a);
void __fixtfti(long double a);
void __fixxfti(long double a);
void __fixunstfsi(long double a);
void __fixunsxfsi(long double a);
void __fixunstfdi(long double a);
void __fixunsxfdi(long double a);
void __fixunstfti(long double a);
void __fixunsxfti(long double a);
void __floatsitf(int i);
void __floatsixf(int i);
void __floatditf(long i);
void __floatdixf(long i);
void __floattitf(long long i);
void __floattixf(long long i);
void __floatunsitf(unsigned int i);
void __floatunsixf(unsigned int i);
void __floatunditf(unsigned long i);
void __floatundixf(unsigned long i);
void __floatuntitf(unsigned long long i);
void __floatuntixf(unsigned long long i);
void __cmptf2(long double a, long double b);
void __unordtf2(long double a, long double b);
void __eqtf2(long double a, long double b);
void __netf2(long double a, long double b);
void __getf2(long double a, long double b);
void __lttf2(long double a, long double b);
void __letf2(long double a, long double b);
void __gttf2(long double a, long double b);
void __powitf2(long double a, int b);
void __powixf2(long double a, int b);

__weak void __addtf3(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __addxf3(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __subtf3(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __subxf3(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __multf3(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __mulxf3(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __divtf3(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __divxf3(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __negtf2(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __negxf2(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __extendsftf2(float a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __extendsfxf2(float a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __extenddftf2(double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __extenddfxf2(double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __truncxfdf2(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __trunctfdf2(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __truncxfsf2(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __trunctfsf2(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __fixtfsi(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __fixxfsi(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __fixtfdi(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __fixxfdi(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __fixtfti(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __fixxfti(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __fixunstfsi(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __fixunsxfsi(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __fixunstfdi(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __fixunsxfdi(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __fixunstfti(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __fixunsxfti(long double a)
{
	ARG_UNUSED(a);
	k_oops();
}

__weak void __floatsitf(int i)
{
	ARG_UNUSED(i);
	k_oops();
}

__weak void __floatsixf(int i)
{
	ARG_UNUSED(i);
	k_oops();
}

__weak void __floatditf(long i)
{
	ARG_UNUSED(i);
	k_oops();
}

__weak void __floatdixf(long i)
{
	ARG_UNUSED(i);
	k_oops();
}

__weak void __floattitf(long long i)
{
	ARG_UNUSED(i);
	k_oops();
}

__weak void __floattixf(long long i)
{
	ARG_UNUSED(i);
	k_oops();
}

__weak void __floatunsitf(unsigned int i)
{
	ARG_UNUSED(i);
	k_oops();
}

__weak void __floatunsixf(unsigned int i)
{
	ARG_UNUSED(i);
	k_oops();
}

__weak void __floatunditf(unsigned long i)
{
	ARG_UNUSED(i);
	k_oops();
}

__weak void __floatundixf(unsigned long i)
{
	ARG_UNUSED(i);
	k_oops();
}

__weak void __floatuntitf(unsigned long long i)
{
	ARG_UNUSED(i);
	k_oops();
}

__weak void __floatuntixf(unsigned long long i)
{
	ARG_UNUSED(i);
	k_oops();
}

__weak void __cmptf2(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __unordtf2(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __eqtf2(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __netf2(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __getf2(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __lttf2(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __letf2(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __gttf2(long double a, long double b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __powitf2(long double a, int b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}

__weak void __powixf2(long double a, int b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	k_oops();
}
