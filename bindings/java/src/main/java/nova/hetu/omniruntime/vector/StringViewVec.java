/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */

package nova.hetu.omniruntime.vector;

import nova.hetu.omniruntime.type.StringViewDataType;

/**
 * string view vec.
 *
 * @since 2026-05-26
 */
public class StringViewVec extends Vec {
    // Package-private (not private): DictionaryVec.getBytes() reuses this layout to decode a
    // StringView-typed dictionary's values, which are a raw native StringView[] array rather than a
    // Vec subclass -- see the comment there.
    static final int STRING_VIEW_BYTES = 16;
    static final int STRING_VIEW_DATA_OFFSET = Integer.BYTES;
    static final int STRING_VIEW_POINTER_OFFSET = 2 * Integer.BYTES;
    static final int INLINE_BYTES = 12;

    public StringViewVec(int size) {
        super(STRING_VIEW_BYTES * size, size, VecEncoding.OMNI_VEC_ENCODING_FLAT, StringViewDataType.STRING_VIEW);
    }

    /**
     * Pool-bound constructor: the native vector is charged to the per-task memory pool decoded from
     * {@code nmmHandle} (0 means no pool), like {@link VarcharVec#VarcharVec(int, long)}.
     *
     * @param size row count
     * @param nmmHandle native memory manager handle of the task
     */
    public StringViewVec(int size, long nmmHandle) {
        super(STRING_VIEW_BYTES * size, size, VecEncoding.OMNI_VEC_ENCODING_FLAT, StringViewDataType.STRING_VIEW,
                nmmHandle);
    }

    public StringViewVec(long nativeVector) {
        super(nativeVector, StringViewDataType.STRING_VIEW, STRING_VIEW_BYTES);
    }

    public StringViewVec(long nativeVector, long nativeVectorValueBufAddress, long nativeVectorNullBufAddress,
            int size) {
        super(nativeVector, nativeVectorValueBufAddress, nativeVectorNullBufAddress, STRING_VIEW_BYTES * size, size,
                StringViewDataType.STRING_VIEW);
    }

    private StringViewVec(StringViewVec vector, int offset, int length) {
        super(vector, offset, length, STRING_VIEW_BYTES * length);
    }

    private StringViewVec(StringViewVec vector, int[] positions, int offset, int length) {
        super(vector, positions, offset, length, STRING_VIEW_BYTES * length);
    }

    public byte[] get(int index) {
        int baseOffset = index * STRING_VIEW_BYTES;
        int length = valuesBuf.getInt(baseOffset);
        if (length <= INLINE_BYTES) {
            return valuesBuf.getBytes(baseOffset + STRING_VIEW_DATA_OFFSET, length);
        }

        long dataAddress = valuesBuf.getLong(baseOffset + STRING_VIEW_POINTER_OFFSET);
        return OmniBufferFactory.create(dataAddress, length).getBytes(0, length);
    }

    /**
     * Set a StringView value at the given index, copying the bytes into a
     * native-owned buffer for non-inline values. Used to materialize a
     * StringView vector from a deserialized offset+bytes broadcast/shuffle
     * payload (see ProtoVecBatchSerializer.deserializeStringViewVec).
     *
     * @param index row index
     * @param value raw content bytes
     */
    public void set(int index, byte[] value) {
        setNative(nativeVector, index, value);
    }

    /**
     * Materialize one portable offset+bytes vector with a single JNI transition.
     * Non-inline values are copied into this vector's native-owned string buffer.
     */
    public void setBatch(byte[] offsets, byte[] values) {
        setBatchNative(nativeVector, offsets, values);
    }

    /**
     * Export the whole vector as one portable offset+bytes payload with a single JNI transition:
     * (size + 1) little-endian int offsets followed by the concatenated values, the layout
     * {@link #setBatch(byte[], byte[])} reads back. NULL rows contribute no bytes.
     *
     * @return offsets and values in one array
     */
    public byte[] getBatch() {
        return getBatchNative(nativeVector);
    }

    @Override
    public StringViewVec slice(int start, int length) {
        return new StringViewVec(this, start, length);
    }

    @Override
    public StringViewVec copyPositions(int[] positions, int offset, int length) {
        return new StringViewVec(this, positions, offset, length);
    }

    @Override
    public int getRealValueBufCapacityInBytes() {
        return STRING_VIEW_BYTES * size;
    }

    private static native void setNative(long nativeVector, int index, byte[] value);

    private static native void setBatchNative(long nativeVector, byte[] offsets, byte[] values);

    private static native byte[] getBatchNative(long nativeVector);
}
