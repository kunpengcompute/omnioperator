/*
 * Copyright (C) 2020-2022. Huawei Technologies Co., Ltd. All rights reserved.
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.
 * The ASF licenses this file to You under the Apache License, Version 2.0
 * (the "License"); you may not use this file except in compliance with
 * the License.  You may obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

package nova.hetu.omniruntime;

import nova.hetu.omniruntime.utils.NativeLog;

import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.Properties;

/**
 * load libomni_runtime.so.
 *
 * @since 2021-07-17
 */
public class OmniLibs {
    private static volatile OmniLibs instance;

    private static final String LIBRARY_NAME = loadLibraryName();

    private static final Logger LOG = LoggerFactory.getLogger(OmniLibs.class);

    private static final int BUFFER_SIZE = 1024;

    private static String loadLibraryName() {
        Properties properties = new Properties();
        try (InputStream in = OmniLibs.class.getResourceAsStream("/omni-version.properties")) {
            if (in == null) {
                throw new IOException("omni-version.properties is missing from the bindings jar");
            }
            properties.load(in);
        } catch (IOException e) {
            throw new ExceptionInInitializerError(e);
        }
        String libraryName = properties.getProperty("omni.library.name");
        if (libraryName == null || libraryName.isEmpty()) {
            throw new ExceptionInInitializerError("omni.library.name is empty");
        }
        return libraryName;
    }

    private OmniLibs() {
        File tempFile = null;
        try {
            String nativeLibraryPath = File.separator + System.mapLibraryName(LIBRARY_NAME);
            tempFile = File.createTempFile(LIBRARY_NAME, ".so");
            try (InputStream in = OmniLibs.class.getResourceAsStream(nativeLibraryPath);
                FileOutputStream fos = new FileOutputStream(tempFile)) {
                int i;
                byte[] buf = new byte[BUFFER_SIZE];
                while ((i = in.read(buf)) != -1) {
                    fos.write(buf, 0, i);
                }
                System.load(tempFile.getCanonicalPath());
            }
        } catch (IOException e) {
            LOG.warn("fail to load library from Jar!errmsg:{}", e.getMessage());
        } finally {
            if (tempFile != null) {
                tempFile.deleteOnExit();
            }
        }
    }

    public static OmniLibs getInstance() {
        if (instance == null) {
            synchronized (OmniLibs.class) {
                if (instance == null) {
                    instance = new OmniLibs();
                    NativeLog.getInstance();
                }
            }
        }
        return instance;
    }

    /**
     * Loading the dll.
     */
    public static void load() {
        getInstance();
    }

    /**
     * Geting the version
     *
     * @return the version string
     */
    public static native String getVersion();
}
