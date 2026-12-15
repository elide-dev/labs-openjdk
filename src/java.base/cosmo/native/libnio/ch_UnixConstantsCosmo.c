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
#include "sun_nio_ch_SocketOptionRegistry_LazyInitialization.h"

#include <netdb.h>
#include <sys/socket.h>
#include <string.h>

JNIEXPORT jint JNICALL
Java_sun_nio_ch_SocketOptionRegistry_00024LazyInitialization_cosmoMagic0
    (JNIEnv *env, jclass cls, jstring name)
{
    const char *key = (*env)->GetStringUTFChars(env, name, NULL);
    if (key == NULL) {
        return 0;
    }

    jint value = 0;
    if (strcmp(key, "IP_MULTICAST_IF") == 0) {
        value = IP_MULTICAST_IF;
    } else if (strcmp(key, "IP_MULTICAST_LOOP") == 0) {
        value = IP_MULTICAST_LOOP;
    } else if (strcmp(key, "IP_MULTICAST_TTL") == 0) {
        value = IP_MULTICAST_TTL;
    } else if (strcmp(key, "IP_TOS") == 0) {
        value = IP_TOS;
    } else if (strcmp(key, "SOL_SOCKET") == 0) {
        value = SOL_SOCKET;
    } else if (strcmp(key, "SO_BROADCAST") == 0) {
        value = SO_BROADCAST;
    } else if (strcmp(key, "SO_KEEPALIVE") == 0) {
        value = SO_KEEPALIVE;
    } else if (strcmp(key, "SO_LINGER") == 0) {
        value = SO_LINGER;
    } else if (strcmp(key, "SO_OOBINLINE") == 0) {
        value = SO_OOBINLINE;
    } else if (strcmp(key, "SO_RCVBUF") == 0) {
        value = SO_RCVBUF;
    } else if (strcmp(key, "SO_REUSEADDR") == 0) {
        value = SO_REUSEADDR;
    } else if (strcmp(key, "SO_REUSEPORT") == 0) {
        value = SO_REUSEPORT;
    } else if (strcmp(key, "SO_SNDBUF") == 0) {
        value = SO_SNDBUF;
    }
    (*env)->ReleaseStringUTFChars(env, name, key);
    return value;
}
