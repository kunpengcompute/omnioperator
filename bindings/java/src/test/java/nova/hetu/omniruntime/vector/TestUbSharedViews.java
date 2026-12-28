/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
package nova.hetu.omniruntime.vector;

import static java.util.Arrays.asList;
import static java.util.Collections.emptyList;
import static java.util.Collections.singletonList;
import static nova.hetu.omniruntime.type.DataType.DataTypeId.OMNI_BYTE;
import static nova.hetu.omniruntime.type.DataType.DataTypeId.OMNI_INT;
import static nova.hetu.omniruntime.type.DataType.DataTypeId.OMNI_STRING_VIEW;
import static org.testng.Assert.assertEquals;
import static org.testng.Assert.assertFalse;
import static org.testng.Assert.assertTrue;
import static org.testng.Assert.fail;

import nova.hetu.omniruntime.memory.RemoteMemoryManager;
import nova.hetu.omniruntime.utils.OmniRuntimeException;
import nova.hetu.omniruntime.utils.VectorBatchSerDeUtil;
import org.testng.annotations.Test;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.nio.ReadOnlyBufferException;
import java.util.LinkedList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.CyclicBarrier;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;
import java.util.concurrent.locks.ReentrantReadWriteLock;

/** Exercises the bindings with the ordinary JNI library and no running UB service. */
public class TestUbSharedViews {
    private static void rejectsStore(Runnable write) {
        try {
            write.run();
            fail("Mapped Build payload accepted a write");
        } catch (ReadOnlyBufferException expected) {
            // No Unsafe store reached the mapping.
        }
    }

    private static void rejectsClosed(Runnable read) {
        try {
            read.run();
            fail("Closed shared view returned a native address or value");
        } catch (IllegalStateException expected) {
            // The native column may already be unmapped.
        }
    }

    @Test
    public void closingTheOwnerInvalidatesItsBuffersButNotAnIndependentSlice() {
        VarcharVec owner = new VarcharVec(2);
        try {
            owner.set(0, new byte[] {1});
            owner.set(1, new byte[] {2, 3});
            owner.makeSharedReadOnly();
            OmniBuffer values = owner.getValuesBuf();
            OmniBuffer nulls = owner.getValueNullsBuf();
            OmniBuffer offsets = owner.getOffsetsBuf();
            try (VarcharVec slice = owner.slice(1, 1)) {
                owner.close();
                rejectsClosed(owner::getNativeVector);
                rejectsClosed(owner::hasNull);
                rejectsClosed(values::getAddress);
                rejectsClosed(() -> values.getByte(0));
                rejectsClosed(() -> nulls.getByte(0));
                rejectsClosed(() -> offsets.getInt(0));
                assertEquals(slice.get(0), new byte[] {2, 3});
                rejectsStore(() -> slice.setNull(0));
            }
        } finally {
            if (!owner.isClosed()) owner.close();
        }
    }

    @Test
    public void invalidPublisherBudgetDoesNotStartThePool() {
        boolean before = RemoteMemoryManager.needsShutdownOnExit();
        for (long bytes : new long[] {0L, -1L, Long.MIN_VALUE}) {
            try {
                RemoteMemoryManager.configureTaskUbPool(bytes);
                fail("Accepted a nonpositive task UB pool size");
            } catch (OmniRuntimeException expected) {
                assertTrue(expected.getMessage().contains("must be positive"));
            }
            assertEquals(RemoteMemoryManager.needsShutdownOnExit(), before);
        }
    }

    @Test
    public void protectsValuesNullsOffsetsAndSlices() {
        try (IntVec keys = new IntVec(2); VarcharVec payload = new VarcharVec(2)) {
            keys.set(1, 9);
            payload.set(0, new byte[] {1});
            payload.set(1, new byte[] {2, 3});
            keys.makeSharedReadOnly();
            payload.makeSharedReadOnly();
            assertFalse(keys.isWritable());
            assertFalse(payload.isWritable());
            rejectsStore(() -> keys.set(1, 0));
            rejectsStore(() -> keys.setNull(1));
            rejectsStore(() -> keys.setNulls(0, new byte[0], 0, 0));
            assertFalse(keys.hasNull());
            rejectsStore(() -> keys.getValuesBuf().setInt(0, 1));
            rejectsStore(() -> keys.setSize(1));
            rejectsStore(() -> payload.set(0, new byte[] {4}));
            rejectsStore(() -> payload.append(payload, 0, 1));
            try (IntVec key = keys.slice(1, 1); VarcharVec text = payload.slice(1, 1)) {
                rejectsStore(() -> key.set(0, -1));
                rejectsStore(() -> text.getOffsetsBuf().setInt(0, 0));
                rejectsStore(() -> text.setNull(0));
                assertEquals(key.get(0), 9);
                assertEquals(text.get(0), new byte[] {2, 3});
            }
            assertFalse(keys.isNull(1));
        }
    }

    @Test
    public void emptyInputsReturnEmptyDescriptorsWithoutCleanupDebt() {
        List<Integer> types = singletonList(OMNI_INT.toValue());
        List<Integer> encodings = singletonList(VecEncoding.OMNI_VEC_ENCODING_FLAT.ordinal());
        long pending = RemoteMemoryManager.getPendingSharedMemoryCleanupBytes();
        boolean before = RemoteMemoryManager.needsShutdownOnExit();
        try (VecBatch empty = new VecBatch(new Vec[0], 0)) {
            List<Long> batches = singletonList(empty.getNativeVectorBatch());
            assertEquals(VectorBatchSerDeUtil.serializeWithName(batches, types, encodings, 1L),
                new String[] {"", ""});
            assertEquals(VectorBatchSerDeUtil.serializeNonCacheWithName(emptyList(), types, encodings, 1L),
                new String[] {"", ""});
        }
        assertEquals(RemoteMemoryManager.getPendingSharedMemoryCleanupBytes(), pending);
        assertEquals(RemoteMemoryManager.needsShutdownOnExit(), before);
    }

    @Test
    public void byteColumnIncludesRowPaddingInCapacityCheck() {
        try {
            VectorBatchSerDeUtil.deserialize("unused", Integer.MAX_VALUE - 63L, 1,
                singletonList(OMNI_BYTE.toValue()), singletonList(0), 1L);
            fail("Accepted rows beyond the shared column padding limit");
        } catch (RemoteMemoryManager.SharedMemoryUnavailableException expected) {
            assertTrue(expected.getMessage().contains("row limit"));
        }
    }

    @Test
    public void invalidTypeTakesPriorityOverJavaBufferCapacity() {
        // The first column alone is too large. The second is not a shared type.
        long rows = 1L << 29;
        for (int invalid : new int[] {OMNI_STRING_VIEW.toValue(), -1}) {
            try {
                VectorBatchSerDeUtil.deserialize("unused", rows, 2,
                    asList(OMNI_INT.toValue(), invalid), asList(0, 0), 1L);
                fail("Invalid type accepted");
            } catch (OmniRuntimeException expected) {
                assertEquals(expected.getClass(), OmniRuntimeException.class);
            }
        }
        try {
            VectorBatchSerDeUtil.deserialize("unused", rows, 1,
                singletonList(OMNI_INT.toValue()), singletonList(0), 1L);
            fail("Oversized Java buffer accepted");
        } catch (RemoteMemoryManager.SharedMemoryUnavailableException expected) {
            // The JNI capacity check rejected this before a mapping was attempted.
        }
    }

    @Test
    public void oversizePublicationLeavesInputOwnedByCaller() {
        try (IntVec keys = new IntVec(1); VecBatch input = new VecBatch(new Vec[] {keys}, 1)) {
            keys.set(0, 17);
            try {
                VectorBatchSerDeUtil.serializeWithName(singletonList(input.getNativeVectorBatch()),
                    singletonList(OMNI_INT.toValue()), singletonList(keys.getEncoding().ordinal()), 1L);
                fail("One byte cannot admit the mapped object");
            } catch (RemoteMemoryManager.SharedMemoryUnavailableException expected) {
                // A clean budget refusal can fall back without parsing an SDK message.
            }
            assertEquals(keys.get(0), 17);
        }
    }

    private static VecBatch newOwnedSharedBatch(Vec[] vectors, int rows) throws Throwable {
        Class<?> type = Class.forName(VectorBatchSerDeUtil.class.getName() + "$OwnedSharedBatch");
        Constructor<?> ctor = type.getDeclaredConstructor(Vec[].class, int.class);
        ctor.setAccessible(true);
        try {
            return (VecBatch) ctor.newInstance(vectors, rows);
        } catch (InvocationTargetException e) {
            throw e.getCause();
        }
    }

    @Test
    public void ownedSharedBatchBlocksSingleColumnCloseAndConcurrentCreateView() throws Throwable {
        IntVec ints = new IntVec(2);
        VarcharVec strings = new VarcharVec(2);
        ints.set(0, 42);
        ints.set(1, 99);
        strings.set(0, new byte[] {'a', 'b'});
        strings.set(1, new byte[] {'c', 'd', 'e'});
        ints.makeSharedReadOnly();
        strings.makeSharedReadOnly();

        VecBatch batch = newOwnedSharedBatch(new Vec[] {ints, strings}, 2);
        try {
            // Single-column close and setClosable(true) must not bypass batch ownership.
            ints.close();
            ints.setClosable(true);
            ints.close();
            ints.unlockCloseOwner(new Object());
            ints.close();
            try {
                ints.closeByOwner(new Object());
                fail("Wrong owner token closed an owned column");
            } catch (IllegalStateException expected) {
                // Only OwnedSharedBatch holds the private token.
            }
            try {
                ints.lockCloseToOwner(new Object());
                fail("Foreign token re-bound an owned column");
            } catch (IllegalStateException expected) {
                // Existing ownership cannot be overwritten.
            }
            assertFalse(ints.isClosed());
            assertEquals(ints.get(0), 42);
            assertEquals(strings.get(1), new byte[] {'c', 'd', 'e'});

            // Concurrent createNativeView vs single-column close attempts.
            CyclicBarrier viewBarrier = new CyclicBarrier(2);
            AtomicReference<Throwable> workerError = new AtomicReference<>();
            Thread closer = new Thread(() -> {
                try {
                    viewBarrier.await(5, TimeUnit.SECONDS);
                    for (int i = 0; i < 64; i++) {
                        ints.setClosable(true);
                        ints.close();
                        strings.setClosable(true);
                        strings.close();
                    }
                } catch (Throwable t) {
                    workerError.compareAndSet(null, t);
                }
            }, "test-single-col-closer");
            closer.start();
            try {
                viewBarrier.await(5, TimeUnit.SECONDS);
                for (int i = 0; i < 64; i++) {
                    long view = VectorBatchSerDeUtil.createNativeView(batch);
                    assertTrue(view != 0L);
                    VectorBatchSerDeUtil.freeNativeView(view);
                }
                closer.join(5000);
                assertFalse(closer.isAlive(), "Single-column closer thread timed out");
            } finally {
                if (closer.isAlive()) {
                    closer.interrupt();
                    closer.join(1000);
                }
            }
            if (workerError.get() != null) {
                throw workerError.get();
            }
            assertFalse(ints.isClosed());
            assertFalse(strings.isClosed());

            // Deterministic read-lock vs batch.close(): hold shared read lock, verify close()
            // waits until the read lease is released, then verify post-close reads fail.
            Field lockField = Vec.class.getDeclaredField("sharedLock");
            lockField.setAccessible(true);
            ReentrantReadWriteLock readLock = (ReentrantReadWriteLock) lockField.get(ints);
            CountDownLatch readerHoldingLock = new CountDownLatch(1);
            CountDownLatch releaseReadLock = new CountDownLatch(1);
            CountDownLatch closeFinished = new CountDownLatch(1);
            AtomicBoolean sawClosed = new AtomicBoolean(false);
            Thread reader = new Thread(() -> {
                try {
                    readLock.readLock().lock();
                    try {
                        assertEquals(ints.get(0), 42);
                        assertFalse(ints.isNull(0));
                        assertFalse(ints.hasNull());
                        assertEquals(strings.get(1), new byte[] {'c', 'd', 'e'});
                        readerHoldingLock.countDown();
                        assertTrue(releaseReadLock.await(5, TimeUnit.SECONDS), "Timed out waiting to release read lock");
                        assertEquals(ints.get(0), 42);
                    } finally {
                        readLock.readLock().unlock();
                    }
                    assertTrue(closeFinished.await(5, TimeUnit.SECONDS), "Timed out waiting for batch.close()");
                    try {
                        ints.get(0);
                        fail("Read after close unexpectedly succeeded");
                    } catch (IllegalStateException expected) {
                        sawClosed.set(true);
                    }
                } catch (Throwable t) {
                    workerError.compareAndSet(null, t);
                }
            }, "test-shared-reader");
            Thread batchCloser = new Thread(() -> {
                try {
                    batch.close();
                } catch (Throwable t) {
                    workerError.compareAndSet(null, t);
                } finally {
                    closeFinished.countDown();
                }
            }, "test-batch-closer");
            reader.start();
            try {
                assertTrue(readerHoldingLock.await(5, TimeUnit.SECONDS), "Reader did not acquire read lock");
                batchCloser.start();
                long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(2);
                while (!readLock.hasQueuedThreads() && System.nanoTime() < deadline) {
                    Thread.sleep(5);
                }
                assertTrue(readLock.hasQueuedThreads(), "batch.close() did not block on held read lock");
                assertFalse(closeFinished.await(80, TimeUnit.MILLISECONDS),
                    "batch.close() completed while read lock was still held");
                assertFalse(ints.isClosed());

                releaseReadLock.countDown();
                assertTrue(closeFinished.await(5, TimeUnit.SECONDS), "batch.close() did not complete after read unlock");
                batchCloser.join(5000);
                reader.join(5000);
                assertFalse(batchCloser.isAlive(), "Batch closer thread timed out");
                assertFalse(reader.isAlive(), "Reader thread timed out");
            } finally {
                releaseReadLock.countDown();
                closeFinished.countDown();
                if (reader.isAlive()) {
                    reader.interrupt();
                    reader.join(1000);
                }
                if (batchCloser.isAlive()) {
                    batchCloser.interrupt();
                    batchCloser.join(1000);
                }
            }
            if (workerError.get() != null) {
                throw workerError.get();
            }
            assertTrue(sawClosed.get());
            assertTrue(ints.isClosed());
            assertTrue(strings.isClosed());
            rejectsClosed(() -> VectorBatchSerDeUtil.createNativeView(batch));
            rejectsClosed(() -> ints.get(0));
            rejectsClosed(() -> strings.get(1));
            batch.close(); // Idempotent after commit.
        } finally {
            batch.close();
        }

        // Plain Vec behavior remains unchanged.
        IntVec plain = new IntVec(1);
        plain.set(0, 7);
        plain.setClosable(false);
        plain.close();
        assertFalse(plain.isClosed());
        assertEquals(plain.get(0), 7);
        plain.setClosable(true);
        plain.close();
        assertTrue(plain.isClosed());
        try {
            plain.close();
            fail("Plain Vec double close should still throw OMNI_DOUBLE_FREE");
        } catch (OmniRuntimeException expected) {
            assertTrue(expected.getMessage().contains("closed"));
        }
    }

    @Test
    public void ownedSharedBatchConstructorFailureLeavesColumnsClosableForRollback() throws Throwable {
        // Failure during super(vectors, rows): previously wrapped columns remain closable.
        IntVec live = new IntVec(1);
        IntVec closed = new IntVec(1);
        live.makeSharedReadOnly();
        closed.makeSharedReadOnly();
        closed.close();
        try {
            newOwnedSharedBatch(new Vec[] {live, closed}, 1);
            fail("OwnedSharedBatch accepted a closed column");
        } catch (IllegalStateException expected) {
            assertFalse(live.isClosed());
        } finally {
            if (!live.isClosed()) live.close();
        }
        assertTrue(live.isClosed());

        // Failure while locking columns after shell allocation: earlier locked columns roll back.
        IntVec first = new IntVec(1);
        IntVec foreignOwned = new IntVec(1);
        Object otherOwner = new Object();
        foreignOwned.lockCloseToOwner(otherOwner);
        try {
            newOwnedSharedBatch(new Vec[] {first, foreignOwned}, 1);
            fail("OwnedSharedBatch accepted a column owned by another batch");
        } catch (IllegalStateException expected) {
            assertFalse(first.isClosed());
        } finally {
            if (!first.isClosed()) first.close();
            foreignOwned.closeByOwner(otherOwner);
        }
        assertTrue(first.isClosed());
        assertTrue(foreignOwned.isClosed());
    }

    @Test
    public void readValidatesNullListsAndElementsAndSetNullChecksWriteBeforeRead() throws Exception {
        try {
            VectorBatchSerDeUtil.deserialize("unused", 1, 1, null, singletonList(0), 1L);
            fail("Accepted null types list");
        } catch (NullPointerException expected) {
            assertEquals(expected.getMessage(), "types");
        }
        try {
            VectorBatchSerDeUtil.deserialize("unused", 1, 1, singletonList(OMNI_INT.toValue()), null, 1L);
            fail("Accepted null encodings list");
        } catch (NullPointerException expected) {
            assertEquals(expected.getMessage(), "encodings");
        }
        try {
            VectorBatchSerDeUtil.deserialize("unused", 1, 2,
                asList(OMNI_INT.toValue(), null), asList(0, 0), 1L);
            fail("Accepted null element in types");
        } catch (IllegalArgumentException expected) {
            assertTrue(expected.getMessage().contains("types") && expected.getMessage().contains("1"));
        }
        try {
            VectorBatchSerDeUtil.deserialize("unused", 1, 2,
                new LinkedList<>(asList(OMNI_INT.toValue(), OMNI_INT.toValue())),
                new LinkedList<>(asList(0, null)), 1L);
            fail("Accepted null element in encodings");
        } catch (IllegalArgumentException expected) {
            assertTrue(expected.getMessage().contains("encodings") && expected.getMessage().contains("1"));
        }

        // Vec.setNull must reject shared writes before touching nullsBuf (even if already closed).
        IntVec vec = new IntVec(1);
        vec.makeSharedReadOnly();
        vec.close();
        rejectsStore(() -> vec.setNull(0));
    }
}
