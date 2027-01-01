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

package gc.tiny;

/*
 * @test TestTinyFlags
 * @summary Verify positive and negative CLI validation for TinyGC flags
 * @requires vm.gc.Tiny
 * @library /test/lib
 * @run driver gc.tiny.TestTinyFlags
 */

import jdk.test.lib.Platform;
import jdk.test.lib.process.OutputAnalyzer;
import jdk.test.lib.process.ProcessTools;

public class TestTinyFlags {

    private static OutputAnalyzer runJvm(String... args) throws Exception {
        ProcessBuilder pb = ProcessTools.createLimitedTestJavaProcessBuilder(args);
        return new OutputAnalyzer(pb.start());
    }

    private static void expectPass(String... flags) throws Exception {
        String[] args = new String[flags.length + 1];
        System.arraycopy(flags, 0, args, 0, flags.length);
        args[flags.length] = "-version";
        OutputAnalyzer out = runJvm(args);
        out.shouldHaveExitValue(0);
    }

    private static void expectFailExperimental(String... flags) throws Exception {
        String[] args = new String[flags.length + 1];
        System.arraycopy(flags, 0, args, 0, flags.length);
        args[flags.length] = "-version";
        OutputAnalyzer out = runJvm(args);
        out.shouldNotHaveExitValue(0);
        out.shouldContain("UnlockExperimentalVMOptions");
    }

    private static void expectFailRange(String... flags) throws Exception {
        String[] args = new String[flags.length + 1];
        System.arraycopy(flags, 0, args, 0, flags.length);
        args[flags.length] = "-version";
        OutputAnalyzer out = runJvm(args);
        out.shouldNotHaveExitValue(0);
        out.shouldNotContain("Unrecognized VM option");
        out.shouldNotContain("hs_err");
    }

    public static void main(String[] args) throws Exception {
        // Positive TinyGCCpuCircuitBreakerPercent boundaries
        expectPass("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyGCCpuCircuitBreakerPercent=0");
        expectPass("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyGCCpuCircuitBreakerPercent=50");
        expectPass("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyGCCpuCircuitBreakerPercent=99");

        // Positive TinyIdleReclaimIntervalMs boundaries
        expectPass("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyIdleReclaimIntervalMs=0");
        expectPass("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyIdleReclaimIntervalMs=200");
        expectPass("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyIdleReclaimIntervalMs=5000");
        expectPass("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyIdleReclaimIntervalMs=3600000");
        if (Platform.is64bit()) {
            // Exact upper bound: max_jlong / 1000000 = 9223372036854
            expectPass("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyIdleReclaimIntervalMs=9223372036854");
        }

        // Negative: experimental flags without UnlockExperimentalVMOptions
        expectFailExperimental("-XX:+UseTinyGC");
        expectFailExperimental("-XX:TinyGCCpuCircuitBreakerPercent=50");
        expectFailExperimental("-XX:TinyIdleReclaimIntervalMs=5000");

        // Negative: out-of-range / invalid values (must not be "Unrecognized VM option")
        expectFailRange("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyGCCpuCircuitBreakerPercent=-1");
        expectFailRange("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyGCCpuCircuitBreakerPercent=100");
        expectFailRange("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyGCCpuCircuitBreakerPercent=150");
        expectFailRange("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyIdleReclaimIntervalMs=-1");
        expectFailRange("-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC", "-XX:TinyIdleReclaimIntervalMs=abc");
        if (Platform.is64bit()) {
            // Overflow above max_jlong / 1000000 must be rejected cleanly with a range error
            OutputAnalyzer overflow = runJvm(
                    "-XX:+UnlockExperimentalVMOptions", "-XX:+UseTinyGC",
                    "-XX:TinyIdleReclaimIntervalMs=9223372036855", "-version");
            overflow.shouldNotHaveExitValue(0);
            overflow.shouldContain("outside the allowed range");
            overflow.shouldNotContain("Unrecognized VM option");
            overflow.shouldNotContain("hs_err");
        }
    }
}
