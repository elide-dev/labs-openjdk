/*
 * Copyright (c) 2026, Oracle and/or its affiliates. All rights reserved.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.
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
 * Please contact Oracle, 500 Oracle Parkway, Redwood Shores, CA 94065 USA
 * or visit www.oracle.com if you need additional information or have any
 * questions.
 */

/*
 * @test
 * @summary Interned strings use reproducible image hashes without changing observed hashes
 * @requires vm.jvmci
 * @requires vm.flagless
 * @modules java.base/java.lang:open
 * @run main/othervm -Xshare:off -XX:+UnlockExperimentalVMOptions -XX:+EnableJVMCI
 *                   -XX:+JVMCIUseStableInternedStringHashes TestInternedStringIdentityHashes
 */

import java.lang.reflect.Field;
import java.util.IdentityHashMap;

public class TestInternedStringIdentityHashes {
    // Mirrors the native-image value hash contract, including signed promotion to long.
    private static int mix(int value) {
        long z = value ^ 0x5DEECE66DL;
        z = (z ^ (z >>> 33)) * 0x62a9d9ed799705f5L;
        return Math.max(1, (int) (((z ^ (z >>> 28)) * 0xcb24d0a5c88c35b3L) >>> 33));
    }

    private static int arrayHash(byte[] bytes) {
        int hash = bytes.length ^ 0x6A09E667;
        for (int i = 0; i < bytes.length; i++) {
            if (i < 32 || i >= bytes.length - 32) {
                hash = 31 * hash + bytes[i];
            }
        }
        return mix(hash);
    }

    private static void check(Object object, int expected) {
        if (System.identityHashCode(object) != expected) {
            throw new AssertionError("Unexpected identity hash for " + object);
        }
    }

    public static void main(String[] args) throws Exception {
        Field value = String.class.getDeclaredField("value");
        value.setAccessible(true);
        check("", mix(0));
        check("\0", mix(0));
        for (int length : new int[] { 31, 32, 33, 63, 64, 65, 128 }) {
            for (char c : new char[] { 'a', 0xff, 0x1234 }) {
                String text = "test-" + String.valueOf(c).repeat(length - 5);
                String canonical = text.intern();
                check(canonical, mix(text.hashCode()));
                byte[] bytes = (byte[]) value.get(canonical);
                check(bytes, arrayHash(bytes));
                if (new String(text.toCharArray()).intern() != canonical) {
                    throw new AssertionError("Lost canonical string");
                }
            }
        }

        String existing = "observed-" + System.nanoTime();
        byte[] backing = (byte[]) value.get(existing);
        IdentityHashMap<Object, Integer> seen = new IdentityHashMap<>();
        seen.put(existing, System.identityHashCode(existing));
        seen.put(backing, System.identityHashCode(backing));
        if (existing.intern() != existing) {
            throw new AssertionError("Expected a new intern");
        }
        check(existing, seen.get(existing));
        check(backing, seen.get(backing));
    }
}
