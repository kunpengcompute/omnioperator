/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2022. All rights reserved.
 */

package nova.hetu.omniruntime.vector;

import static org.testng.Assert.assertEquals;

import nova.hetu.omniruntime.type.ArrayDataType;
import nova.hetu.omniruntime.type.DoubleDataType;

import org.testng.annotations.Test;

import java.util.ArrayList;
import java.util.List;

/**
 * test vec batch
 *
 * @since 2021-6-23
 */
public class TestVecBatch {
    @Test
    public void testFindGroupStartsForArrayKeys() {
        try (ArrayVec keys = new ArrayVec(new ArrayDataType(DoubleDataType.DOUBLE), 8, true)) {
            DoubleVec elements = new DoubleVec(6);
            keys.addElements(elements);
            elements.setNull(0);
            elements.setNull(1);
            elements.set(2, -0.0);
            elements.set(3, 0.0);
            elements.set(4, Double.NaN);
            elements.set(5, Double.longBitsToDouble(0x7ff8000000000001L));
            keys.setNull(0);
            keys.setNull(1);
            keys.addOffsets(new int[]{0, 0, 0, 1, 2, 3, 4, 5, 6});

            assertEquals(VecBatch.findGroupStarts(new long[]{keys.getNativeVector()}, 8), new int[]{0, 2, 4, 6});
        }
    }

    /**
     * test new vec batch
     */
    @Test
    public void testNewVecBatch() {
        int vecCount = 10;
        int rowCount = 1024;
        Vec[] vecArray = new Vec[vecCount];
        for (int i = 0; i < vecCount; i++) {
            vecArray[i] = new LongVec(rowCount);
        }
        VecBatch vecBatch = new VecBatch(vecArray, rowCount);
        vecBatch.releaseAllVectors();
        vecBatch.close();
    }

    @Test
    public void testNewVecBatchWithEmptyVectors() {
        // for load libomni_runtime.so
        LongVec vec = new LongVec(1);
        vec.close();
        List<Vec> emptyVecs = new ArrayList<>();
        int rowCount = 100;
        VecBatch vecBatch = new VecBatch(emptyVecs, rowCount);
        assertEquals(vecBatch.getRowCount(), rowCount);
        assertEquals(vecBatch.getVectorCount(), 0);
        vecBatch.releaseAllVectors();
        vecBatch.close();

        // rowcount and vectorcount is 0
        VecBatch vecBatch1 = new VecBatch(emptyVecs, 0);
        assertEquals(vecBatch1.getRowCount(), 0);
        assertEquals(vecBatch1.getVectorCount(), 0);
        vecBatch1.releaseAllVectors();
        vecBatch1.close();
    }
}
