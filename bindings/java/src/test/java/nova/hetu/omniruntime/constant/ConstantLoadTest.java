/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2020-2021. All rights reserved.
 */

package nova.hetu.omniruntime.constant;

import static nova.hetu.omniruntime.constants.FunctionType.OMNI_AGGREGATION_TYPE_SUM;
import static nova.hetu.omniruntime.constants.Status.OMNI_STATUS_ERROR;
import static nova.hetu.omniruntime.constants.Status.OMNI_STATUS_FINISHED;
import static nova.hetu.omniruntime.constants.Status.OMNI_STATUS_NORMAL;
import static org.testng.Assert.assertEquals;

import nova.hetu.omniruntime.OmniLibs;
import nova.hetu.omniruntime.constants.FunctionType;
import nova.hetu.omniruntime.constants.Status;

import org.testng.annotations.Test;

import java.io.IOException;
import java.io.InputStream;
import java.util.Properties;

/**
 * The type Constant load test.
 *
 * @since 2021-07-13
 */
public class ConstantLoadTest {
    /**
     * Test load constant.
     */
    @Test
    public void testLoadConstant() {
        Status status = OMNI_STATUS_NORMAL;
        assertEquals(status.getValue(), 0);
        status = OMNI_STATUS_ERROR;
        assertEquals(status.getValue(), -1);
        status = OMNI_STATUS_FINISHED;
        assertEquals(status.getValue(), 1);

        FunctionType functionType = OMNI_AGGREGATION_TYPE_SUM;
        assertEquals(functionType.getValue(), 0);
    }

    /**
     * Test equals.
     */
    @Test
    public void testEquals() {
        Status status = OMNI_STATUS_NORMAL;
        assertEquals(status.getValue(), 0);
    }

    /**
     * Test getVersion.
     */
    @Test
    public void testGetVersion() {
        String version = OmniLibs.getVersion();
        Properties properties = new Properties();
        try (InputStream in = ConstantLoadTest.class.getResourceAsStream("/omni-version.properties")) {
            if (in == null) {
                throw new AssertionError("omni-version.properties is missing");
            }
            properties.load(in);
        } catch (IOException e) {
            throw new AssertionError("omni-version.properties is missing", e);
        }
        String expected = "Product Name: Kunpeng BoostKit" + System.lineSeparator()
                + "Product Version: " + properties.getProperty("omni.product.version")
                + System.lineSeparator() + "Component Name: BoostKit-omniop"
                + System.lineSeparator() + "Component Version: " + properties.getProperty("omni.runtime.version");
        assertEquals(version, expected);
    }
}
