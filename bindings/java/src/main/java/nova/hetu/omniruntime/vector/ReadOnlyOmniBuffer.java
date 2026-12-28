package nova.hetu.omniruntime.vector;

import java.nio.ReadOnlyBufferException;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.locks.ReentrantReadWriteLock;

/**
 * Mapped Build columns must never reach an Unsafe store, including through getValuesBuf().
 * Read methods hold the vector's shared read lock so concurrent close() waits for active reads.
 */
final class ReadOnlyOmniBuffer extends OmniBufferUnsafeV8 {
    private final AtomicBoolean closed;
    private final ReentrantReadWriteLock lock;
    private final ReentrantReadWriteLock.ReadLock readLock;

    ReadOnlyOmniBuffer(OmniBuffer buffer, AtomicBoolean closed, ReentrantReadWriteLock lock) {
        super(buffer.getAddress(), buffer.getCapacity());
        this.closed = closed;
        this.lock = lock;
        this.readLock = lock.readLock();
    }

    private long checkedAddress() {
        if (closed.get()) throw new IllegalStateException("Shared vector is closed");
        return super.getAddress();
    }

    /** Raw address is only valid while the caller keeps the owning vector/batch open. */
    @Override
    public long getAddress() {
        if (lock.getReadHoldCount() > 0) return checkedAddress();
        readLock.lock();
        try { return checkedAddress(); } finally { readLock.unlock(); }
    }

    @Override public byte getByte(int index) {
        readLock.lock(); try { return super.getByte(index); } finally { readLock.unlock(); }
    }
    @Override public void getBytes(int index, byte[] target, int targetIndex, int length) {
        readLock.lock(); try { super.getBytes(index, target, targetIndex, length); } finally { readLock.unlock(); }
    }
    @Override public short getShort(int index) {
        readLock.lock(); try { return super.getShort(index); } finally { readLock.unlock(); }
    }
    @Override public void getShortArray(int index, short[] target, int targetIndex, int length) {
        readLock.lock(); try { super.getShortArray(index, target, targetIndex, length); } finally { readLock.unlock(); }
    }
    @Override public int getInt(int index) {
        readLock.lock(); try { return super.getInt(index); } finally { readLock.unlock(); }
    }
    @Override public void getIntArray(int index, int[] target, int targetIndex, int length) {
        readLock.lock(); try { super.getIntArray(index, target, targetIndex, length); } finally { readLock.unlock(); }
    }
    @Override public long getLong(int index) {
        readLock.lock(); try { return super.getLong(index); } finally { readLock.unlock(); }
    }
    @Override public void getLongArray(int index, long[] target, int targetIndex, int length) {
        readLock.lock(); try { super.getLongArray(index, target, targetIndex, length); } finally { readLock.unlock(); }
    }
    @Override public double getDouble(int index) {
        readLock.lock(); try { return super.getDouble(index); } finally { readLock.unlock(); }
    }
    @Override public void getDoubleArray(int index, double[] target, int targetIndex, int length) {
        readLock.lock(); try { super.getDoubleArray(index, target, targetIndex, length); } finally { readLock.unlock(); }
    }
    @Override public float getFloat(int index) {
        readLock.lock(); try { return super.getFloat(index); } finally { readLock.unlock(); }
    }
    @Override public void getFloatArray(int index, float[] target, int targetIndex, int length) {
        readLock.lock(); try { super.getFloatArray(index, target, targetIndex, length); } finally { readLock.unlock(); }
    }

    @Override public void setByte(int index, byte value) { throw new ReadOnlyBufferException(); }
    @Override public void setBytes(int index, byte[] src, int srcStart, int length) { throw new ReadOnlyBufferException(); }
    @Override public void setShort(int index, short value) { throw new ReadOnlyBufferException(); }
    @Override public void setShortArray(int index, short[] src, int srcIndex, int length) { throw new ReadOnlyBufferException(); }
    @Override public void setInt(int index, int value) { throw new ReadOnlyBufferException(); }
    @Override public void setIntArray(int index, int[] src, int srcIndex, int length) { throw new ReadOnlyBufferException(); }
    @Override public void setLong(int index, long value) { throw new ReadOnlyBufferException(); }
    @Override public void setLongArray(int index, long[] src, int srcIndex, int length) { throw new ReadOnlyBufferException(); }
    @Override public void setDouble(int index, double value) { throw new ReadOnlyBufferException(); }
    @Override public void setDoubleArray(int index, double[] src, int srcIndex, int length) { throw new ReadOnlyBufferException(); }
    @Override public void setFloat(int index, float value) { throw new ReadOnlyBufferException(); }
    @Override public void setFloatArray(int index, float[] src, int srcIndex, int length) { throw new ReadOnlyBufferException(); }
}
