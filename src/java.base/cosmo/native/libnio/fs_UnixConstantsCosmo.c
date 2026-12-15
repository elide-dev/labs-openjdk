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
#include "jni.h"
#include "sun_nio_fs_UnixConstants.h"

#include <fcntl.h>
#include <string.h>

JNIEXPORT jint JNICALL
Java_sun_nio_fs_UnixConstants_cosmoMagic0
    (JNIEnv *env, jclass cls, jstring name)
{
    const char *key = (*env)->GetStringUTFChars(env, name, NULL);
    if (key == NULL) {
        return 0;
    }

    jint value = 0;
    if (strcmp(key, "AT_FDCWD") == 0) {
        value = AT_FDCWD;
    } else if (strcmp(key, "AT_SYMLINK_NOFOLLOW") == 0) {
        value = AT_SYMLINK_NOFOLLOW;
    } else if (strcmp(key, "AT_REMOVEDIR") == 0) {
        value = AT_REMOVEDIR;
    }
    (*env)->ReleaseStringUTFChars(env, name, key);
    return value;
}
