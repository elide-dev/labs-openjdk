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
 * @summary CDS archives must match the identity hash policy of the current VM
 * @requires vm.jvmci & vm.flagless & vm.cds
 * @library /test/lib
 * @run driver TestStableIdentityCDS
 */

import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;

import jdk.test.lib.process.OutputAnalyzer;
import jdk.test.lib.process.ProcessTools;

public class TestStableIdentityCDS {
    private static OutputAnalyzer run(String... options) throws Exception {
        List<String> command = new ArrayList<>(List.of("-XX:+UnlockExperimentalVMOptions",
                "-XX:SharedArchiveFile=" + Path.of("identity.jsa").toAbsolutePath(), "-cp", ""));
        command.addAll(List.of(options));
        return ProcessTools.executeProcess(ProcessTools.createLimitedTestJavaProcessBuilder(command));
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 0) {
            int expected = "bootstrap\tjava/lang/String".hashCode() & 0x7fffffff;
            if (System.identityHashCode(String.class) != expected) {
                throw new AssertionError("Unexpected String mirror identity hash");
            }
            return;
        }

        run("-Xshare:dump").shouldHaveExitValue(0);
        run("-Xshare:on", "-cp", System.getProperty("java.class.path"),
                TestStableIdentityCDS.class.getName(), "verify").shouldHaveExitValue(0);
        String classes = "-XX:-JVMCIUseStableClassIdentityHashCodes";
        String strings = "-XX:-JVMCIUseStableInternedStringHashes";
        for (String flag : List.of(classes, strings)) {
            run("-Xshare:auto", "-Xlog:cds=info", flag, "-version")
                    .shouldHaveExitValue(0).shouldContain("different identity hash policy");
            run("-Xshare:on", flag, "-version").shouldNotHaveExitValue(0);
        }

        run("-Xshare:dump", classes, strings).shouldHaveExitValue(0);
        run("-Xshare:on", classes, strings, "-version").shouldHaveExitValue(0);
        run("-Xshare:on", "-version").shouldNotHaveExitValue(0);
    }
}
