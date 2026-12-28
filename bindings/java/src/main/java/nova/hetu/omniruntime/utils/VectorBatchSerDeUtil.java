package nova.hetu.omniruntime.utils;

import nova.hetu.omniruntime.OmniLibs;
import nova.hetu.omniruntime.type.DataType.DataTypeId;
import nova.hetu.omniruntime.vector.BooleanVec;
import nova.hetu.omniruntime.vector.ByteVec;
import nova.hetu.omniruntime.vector.Decimal128Vec;
import nova.hetu.omniruntime.vector.DoubleVec;
import nova.hetu.omniruntime.vector.FloatVec;
import nova.hetu.omniruntime.vector.IntVec;
import nova.hetu.omniruntime.vector.LongVec;
import nova.hetu.omniruntime.vector.ShortVec;
import nova.hetu.omniruntime.vector.VarcharVec;
import nova.hetu.omniruntime.vector.Vec;
import nova.hetu.omniruntime.vector.VecBatch;

import java.util.List;
import java.util.Objects;

/**
 * Default reads are read-only mapped views. Close all views before unmap/ack.
 * Zero rows publish no object: both named serialize methods return ["", ""].
 */
public final class VectorBatchSerDeUtil {
    static { OmniLibs.load(); }
    private VectorBatchSerDeUtil() {}

    /** Returns [name, JSON descriptor]; identity never depends on parsing JSON. */
    public static String[] serializeWithName(List<Long> batches, List<Integer> types,
            List<Integer> encodings, long maxMappedBytes) {
        return serializeNamedNative(checkedBatches(batches, maxMappedBytes),
            toArray(types, "types"), toArray(encodings, "encodings"), maxMappedBytes);
    }

    /** Creates a non-cacheable named object for shared BHJ. The reader derives its mode from the name. */
    public static String[] serializeNonCacheWithName(List<Long> batches, List<Integer> types,
            List<Integer> encodings, long maxMappedBytes) {
        return serializeNamedNonCacheNative(checkedBatches(batches, maxMappedBytes),
            toArray(types, "types"), toArray(encodings, "encodings"), maxMappedBytes);
    }

    private static long[] checkedBatches(List<Long> batches, long maxMappedBytes) {
        long[] addrs = toLongArray(batches, "batches");
        if (maxMappedBytes <= 0) throw new IllegalArgumentException("Shared mapped-byte budget must be positive");
        return addrs;
    }

    /**
     * Creates independent native Vector/shell owners sharing the mapped payload.
     * Transfer the returned batch to a native operator at most once, or release it
     * with freeNativeView; the original Java batch may be closed independently once created.
     */
    public static long createNativeView(VecBatch batch) {
        if (!(batch instanceof OwnedSharedBatch)) {
            throw new IllegalArgumentException("Native shared view requires a batch returned by this serializer");
        }
        return ((OwnedSharedBatch) batch).createNativeView();
    }

    /** Releases an untransferred native view, including its columns. */
    public static void freeNativeView(long address) {
        if (address != 0) freeNativeViewNative(address);
    }

    public static VecBatch deserialize(String name, long rows, int columns,
            List<Integer> types, List<Integer> encodings, long mappedBytes) {
        return read(name, rows, columns, types, encodings, mappedBytes, true);
    }

    public static VecBatch deserializeSnapshot(String name, long rows, int columns,
            List<Integer> types, List<Integer> encodings, long mappedBytes) {
        return read(name, rows, columns, types, encodings, mappedBytes, false);
    }

    private static VecBatch read(String name, long rows, int columns,
            List<Integer> types, List<Integer> encodings, long mappedBytes, boolean direct) {
        Objects.requireNonNull(types, "types");
        Objects.requireNonNull(encodings, "encodings");
        if (rows <= 0 || rows > Integer.MAX_VALUE || columns <= 0 || mappedBytes <= 0
                || columns != types.size() || columns != encodings.size()) {
            throw new IllegalArgumentException("Invalid shared VectorBatch dimensions");
        }
        int[] typeIds = toArray(types, "types");
        int encIdx = 0;
        for (Integer encoding : encodings) requireElement(encoding, "encodings", encIdx++);
        Vec[] vectors = new Vec[columns];
        long[] addresses = deserializeNative(name, rows, typeIds, mappedBytes, direct);
        if (addresses == null) throw new IllegalStateException("Native shared deserializer returned null");
        int created = 0;
        try {
            if (addresses.length != columns) {
                throw new IllegalStateException("Native shared vector count differs from schema");
            }
            for (; created < columns; created++) {
                vectors[created] = wrap(typeIds[created], addresses[created]);
                if (direct) vectors[created].makeSharedReadOnly();
            }
            return new OwnedSharedBatch(vectors, (int) rows);
        } catch (RuntimeException | Error failure) {
            for (int i = 0; i < created; i++) {
                try { vectors[i].close(); }
                catch (RuntimeException | Error cleanup) { failure.addSuppressed(cleanup); }
            }
            try { freeVectorsNative(addresses, created); }
            catch (RuntimeException | Error cleanup) { failure.addSuppressed(cleanup); }
            throw failure;
        }
    }

    // Owns both the native shell and its newly wrapped columns; single-column close is locked to closeOwner.
    private static final class OwnedSharedBatch extends VecBatch {
        private final Object closeOwner = new Object();
        private boolean closed;

        OwnedSharedBatch(Vec[] vectors, int rows) {
            super(vectors, rows);
            if (super.getNativeVectorBatch() == 0) {
                throw new IllegalStateException("Cannot allocate shared batch shell");
            }
            int locked = 0;
            try {
                for (; locked < vectors.length; locked++) vectors[locked].lockCloseToOwner(closeOwner);
            } catch (RuntimeException | Error failure) {
                for (int i = 0; i < locked; i++) vectors[i].unlockCloseOwner(closeOwner);
                try { VecBatch.freeVectorBatchNative(super.getNativeVectorBatch()); }
                catch (RuntimeException | Error cleanup) { failure.addSuppressed(cleanup); }
                throw failure;
            }
        }

        @Override public Vec[] getVectors() { return super.getVectors().clone(); }

        @Override
        public synchronized long getNativeVectorBatch() {
            if (closed) throw new IllegalStateException("Shared batch is closed");
            for (Vec vector : super.getVectors()) {
                if (vector.isClosed()) throw new IllegalStateException("Shared batch contains a closed column");
            }
            return super.getNativeVectorBatch();
        }

        synchronized long createNativeView() { return createNativeViewNative(getNativeVectorBatch()); }

        @Override
        public synchronized void releaseAllVectors() {
            Throwable failure = null;
            for (Vec vector : super.getVectors()) {
                try { if (!vector.isClosed()) vector.closeByOwner(closeOwner); }
                catch (RuntimeException | Error cleanup) {
                    if (failure == null) failure = cleanup;
                    else failure.addSuppressed(cleanup);
                }
            }
            if (failure instanceof Error) throw (Error) failure;
            if (failure != null) throw (RuntimeException) failure;
        }

        @Override
        public synchronized void close() {
            if (closed) return;
            releaseAllVectors();
            VecBatch.freeVectorBatchNative(super.getNativeVectorBatch());
            closed = true;
        }
    }

    private static <T> T requireElement(T value, String field, int index) {
        if (value == null) throw new IllegalArgumentException("Null shared batch " + field + " element at index " + index);
        return value;
    }

    private static int[] toArray(List<Integer> values, String field) {
        Objects.requireNonNull(values, field);
        int[] result = new int[values.size()];
        int i = 0;
        for (Integer value : values) { result[i] = requireElement(value, field, i); i++; }
        return result;
    }

    private static long[] toLongArray(List<Long> values, String field) {
        Objects.requireNonNull(values, field);
        long[] result = new long[values.size()];
        int i = 0;
        for (Long value : values) { result[i] = requireElement(value, field, i); i++; }
        return result;
    }

    private static Vec wrap(int id, long address) {
        switch (DataTypeId.fromValue(id)) {
            case OMNI_BYTE: return new ByteVec(address);
            case OMNI_BOOLEAN: return new BooleanVec(address);
            case OMNI_SHORT: return new ShortVec(address);
            case OMNI_INT: case OMNI_DATE32: return new IntVec(address);
            case OMNI_DATE64: case OMNI_LONG: case OMNI_TIMESTAMP: case OMNI_DECIMAL64: return new LongVec(address);
            case OMNI_FLOAT: return new FloatVec(address);
            case OMNI_DOUBLE: return new DoubleVec(address);
            case OMNI_DECIMAL128: return new Decimal128Vec(address);
            case OMNI_CHAR: case OMNI_VARBINARY: case OMNI_VARCHAR: return new VarcharVec(address);
            default: throw new IllegalArgumentException("Unsupported shared VectorBatch type " + id);
        }
    }

    private static native String[] serializeNamedNative(long[] batches, int[] types, int[] encodings, long maxMappedBytes);
    private static native String[] serializeNamedNonCacheNative(long[] batches, int[] types, int[] encodings,
            long maxMappedBytes);
    private static native long createNativeViewNative(long batch);
    private static native void freeNativeViewNative(long batch);
    private static native long[] deserializeNative(String name, long rows, int[] types, long mappedBytes, boolean direct);
    private static native void freeVectorsNative(long[] addresses, int start);
}
