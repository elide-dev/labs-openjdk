/*
 * Copyright (c) Elide Technologies.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.  Elide designates this
 * particular file as subject to the "Classpath" exception as provided
 * by Oracle in the LICENSE file for building OpenJDK.
 *
 * This code is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * version 2 for more details (a copy is included in the LICENSE file that
 * accompanied this code).
 *
 * You should have received a copy of the GNU General Public License version
 * 2 along with this work; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 */
#include <stdint.h>
#include <stdlib.h>
#include <sys/random.h>

/*
 * Cosmopolitan 5.1 does not supply the stack protector runtime. In particular,
 * the x86-64 Linux guard location (%fs:0x28) is the pthread pointer in Cosmo.
 * Build the JDK libraries with GCC's global guard ABI instead. Seed the guard
 * before ordinary constructors run and fail closed if entropy is unavailable.
 */
__attribute__((visibility("hidden"))) uintptr_t __stack_chk_guard;

__attribute__((constructor(101)))
static void initStackGuard(void) {
    if (getentropy(&__stack_chk_guard, sizeof(__stack_chk_guard)) != 0) {
        _Exit(127);
    }
    /* A string copy cannot reproduce a guard containing a leading zero. */
    __stack_chk_guard &= ~(uintptr_t)0xff;
    if (__stack_chk_guard == 0) {
        _Exit(127);
    }
}

__attribute__((noreturn, visibility("hidden")))
void __stack_chk_fail(void) {
    _Exit(127);
}
