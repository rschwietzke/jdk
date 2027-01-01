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
 */

package gc.liny;

/**
 * @test TestLinyGCClassUnloading
 * @requires vm.gc.Liny
 * @summary Verify LinyGC unloads unreachable classes and classloaders in both parallel and serial Major GC modes
 * @modules java.management
 * @run main/othervm -XX:+UseLinyGC gc.liny.TestLinyGCClassUnloading
 * @run main/othervm -XX:+UseLinyGC -XX:-LinyParallelMajorGC gc.liny.TestLinyGCClassUnloading
 */

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.lang.management.ClassLoadingMXBean;
import java.lang.management.ManagementFactory;
import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.List;

public class TestLinyGCClassUnloading {
    public static final class Dummy {
        public int value() { return 42; }
    }

    static final class IsolatedLoader extends ClassLoader {
        private final String targetName;
        private final byte[] bytecode;

        IsolatedLoader(String targetName, byte[] bytecode) {
            super(null);
            this.targetName = targetName;
            this.bytecode = bytecode;
        }

        @Override
        protected Class<?> findClass(String name) throws ClassNotFoundException {
            if (name.equals(targetName)) {
                return defineClass(name, bytecode, 0, bytecode.length);
            }
            throw new ClassNotFoundException(name);
        }
    }

    private static byte[] readClassBytes(Class<?> cls) throws Exception {
        String resource = cls.getName().replace('.', '/') + ".class";
        try (InputStream in = cls.getClassLoader().getResourceAsStream(resource)) {
            if (in == null) {
                throw new IllegalStateException("Could not find " + resource);
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            in.transferTo(out);
            return out.toByteArray();
        }
    }

    public static void main(String[] args) throws Exception {
        ClassLoadingMXBean clBean = ManagementFactory.getClassLoadingMXBean();
        byte[] dummyBytes = readClassBytes(Dummy.class);
        String name = Dummy.class.getName();

        long unloadedBefore = clBean.getUnloadedClassCount();
        List<WeakReference<Class<?>>> refs = new ArrayList<>();

        for (int i = 0; i < 64; i++) {
            IsolatedLoader loader = new IsolatedLoader(name, dummyBytes);
            Class<?> c = loader.loadClass(name);
            Object inst = c.getDeclaredConstructor().newInstance();
            if (inst.getClass() != c) {
                throw new AssertionError("Unexpected class");
            }
            refs.add(new WeakReference<>(c));
        }

        for (int i = 0; i < 3; i++) {
            System.gc();
        }

        int cleared = 0;
        for (WeakReference<Class<?>> r : refs) {
            if (r.get() == null) {
                cleared++;
            }
        }
        long unloadedAfter = clBean.getUnloadedClassCount();
        if (cleared < 32 || unloadedAfter <= unloadedBefore) {
            throw new IllegalStateException(
                "Expected classes to be unloaded: cleared=" + cleared +
                "/64, unloadedBefore=" + unloadedBefore + ", unloadedAfter=" + unloadedAfter);
        }
    }
}
