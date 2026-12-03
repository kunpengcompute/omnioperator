/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2022. All rights reserved.
 */

package nova.hetu.omniruntime.vector.serialize;

import com.google.protobuf.ByteString;

import nova.hetu.omniruntime.type.CharDataType;
import nova.hetu.omniruntime.type.DataType;
import nova.hetu.omniruntime.type.Date32DataType;
import nova.hetu.omniruntime.type.Date64DataType;
import nova.hetu.omniruntime.type.DecimalDataType;
import nova.hetu.omniruntime.type.VarcharDataType;
import nova.hetu.omniruntime.type.VarBinaryDataType;
import nova.hetu.omniruntime.type.ArrayDataType;
import nova.hetu.omniruntime.type.StructDataType;
import nova.hetu.omniruntime.type.MapDataType;
import nova.hetu.omniruntime.utils.OmniErrorType;
import nova.hetu.omniruntime.utils.OmniRuntimeException;
import nova.hetu.omniruntime.vector.BooleanVec;
import nova.hetu.omniruntime.vector.ConstVec;
import nova.hetu.omniruntime.vector.ContainerVec;
import nova.hetu.omniruntime.vector.Decimal128Vec;
import nova.hetu.omniruntime.vector.DictionaryVec;
import nova.hetu.omniruntime.vector.DoubleVec;
import nova.hetu.omniruntime.vector.IntVec;
import nova.hetu.omniruntime.vector.JvmUtils;
import nova.hetu.omniruntime.vector.LongVec;
import nova.hetu.omniruntime.vector.OmniBuffer;
import nova.hetu.omniruntime.vector.OmniBufferFactory;
import nova.hetu.omniruntime.vector.ShortVec;
import nova.hetu.omniruntime.vector.ByteVec;
import nova.hetu.omniruntime.vector.VarcharVec;
import nova.hetu.omniruntime.vector.FloatVec;
import nova.hetu.omniruntime.vector.ArrayVec;
import nova.hetu.omniruntime.vector.StructVec;
import nova.hetu.omniruntime.vector.MapVec;
import nova.hetu.omniruntime.vector.Vec;
import nova.hetu.omniruntime.vector.VecBatch;
import nova.hetu.omniruntime.vector.VecEncoding;
import nova.hetu.omniruntime.vector.VecFactory;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * VecBatchSerializer implementation of protobuf.
 *
 * @since 2021-09-13
 */
public class ProtoVecBatchSerializer implements VecBatchSerializer {
    @Override
    public byte[] serialize(VecBatch vecBatch) {
        VecBatchSerde.VecBatch.Builder vecBatchBuilder = VecBatchSerde.VecBatch.newBuilder();

        // set vectors
        int index = 0;
        for (Vec vector : vecBatch.getVectors()) {
            VecBatchSerde.Vec vec = buildProtoVec(vector, null);
            vecBatchBuilder.addVectors(index, vec);
            index++;
        }

        return vecBatchBuilder.setRowCount(vecBatch.getRowCount()).setVecCount(vecBatch.getVectorCount()).build()
                .toByteArray();
    }

    private VecBatchSerde.Vec buildProtoVec(Vec vec, int[] ids) {
        VecBatchSerde.Vec.Builder protoVecBuilder = VecBatchSerde.Vec.newBuilder();
        VecBatchSerde.DataTypeExt.Builder protoDataTypeExtBuild = VecBatchSerde.DataTypeExt.newBuilder();
        VecBatchSerde.VecEncoding.Builder protoVecEncodingBuild = VecBatchSerde.VecEncoding.newBuilder();
        DataType dataType = vec.getType();
        VecEncoding encoding = vec.getEncoding();
        protoDataTypeExtBuild.setId(VecBatchSerde.DataTypeExt.DataTypeId.valueOf(dataType.getId().name()));
        protoVecEncodingBuild.setEncodingId(encoding.ordinal());
        switch (encoding) {
            case OMNI_VEC_ENCODING_FLAT:
                setProtoDataTypeExt(protoDataTypeExtBuild, dataType);
                break;
            case OMNI_VEC_ENCODING_DICTIONARY: {
                DictionaryVec dictionaryVec = (DictionaryVec) vec;
                Vec dictionary = dictionaryVec.expandDictionary();
                VecBatchSerde.Vec protoVec = buildProtoVec(dictionary, null);
                dictionary.close();
                return protoVec;
            }
            case OMNI_VEC_ENCODING_CONST: {
                ConstVec constVec = (ConstVec) vec;
                Vec flatVec = constVec.expandToFlat();
                VecBatchSerde.Vec protoVec = buildProtoVec(flatVec, null);
                flatVec.close();
                return protoVec;
            }
            case OMNI_VEC_ENCODING_CONTAINER: {
                ContainerVec containerVec = (ContainerVec) vec;
                int vecCount = containerVec.getDataTypes().length;
                DataType[] subVecTypes = containerVec.getDataTypes();
                for (int i = 0; i < vecCount; i++) {
                    Vec subVec = VecFactory.create(containerVec.getVector(i), containerVec.getVecEncoding(i),
                            subVecTypes[i]);
                    VecBatchSerde.Vec subProtoVec = buildProtoVec(subVec, null);
                    protoVecBuilder.addSubVectors(subProtoVec);
                }
                break;
            }
            case OMNI_ENCODING_ARRAY: {
                ArrayVec arrayVec = (ArrayVec) vec;
                Vec elementVec = arrayVec.getElementVec();
                VecBatchSerde.Vec elementProtoVec = buildProtoVec(elementVec, null);
                protoDataTypeExtBuild.addChildren(elementProtoVec.getTypeExt());
                protoVecBuilder.addSubVectors(elementProtoVec);
                break;
            }
            case OMNI_ENCODING_STRUCT: {
                StructVec structVec = (StructVec) vec;
                for (int i = 0; i < structVec.getChildren().length; i++) {
                    Vec childVec = structVec.getChild(i);
                    VecBatchSerde.Vec childProtoVec = buildProtoVec(childVec, null);
                    protoVecBuilder.addSubVectors(childProtoVec);
                    protoDataTypeExtBuild.addChildren(childProtoVec.getTypeExt());
                }
                break;
            }
            case OMNI_ENCODING_MAP: {
                MapVec mapVec = (MapVec) vec;
                Vec keyVec = mapVec.getKeyVec();
                Vec valueVec = mapVec.getValueVec();
                VecBatchSerde.Vec protoKeyVec = buildProtoVec(keyVec, null);
                VecBatchSerde.Vec protoValueVec = buildProtoVec(valueVec, null);
                protoDataTypeExtBuild.addChildren(protoKeyVec.getTypeExt());
                protoDataTypeExtBuild.addChildren(protoValueVec.getTypeExt());
                protoVecBuilder.addSubVectors(protoKeyVec);
                protoVecBuilder.addSubVectors(protoValueVec);
                break;
            }
            default:
                throw new IllegalStateException("Unexpected encoding: " + encoding);
        }

        Vec compactVec = compactVec(vec, ids);

        ByteBuffer valueBuf;
        if (compactVec instanceof MapVec) {
            MapVec mapVec = (MapVec) compactVec;
            ByteBuffer offsetsBuf = JvmUtils.directBuffer(mapVec.getOffsetsBuf());
            offsetsBuf.limit(mapVec.getRealOffsetBufCapacityInBytes());
            protoVecBuilder.setOffsets(ByteString.copyFrom(offsetsBuf));
        } else if (compactVec instanceof ArrayVec) {
            ArrayVec arrayVec = (ArrayVec) compactVec;
            ByteBuffer offsetsBuf = JvmUtils.directBuffer(arrayVec.getOffsetsBuf());
            offsetsBuf.limit(arrayVec.getRealOffsetBufCapacityInBytes());
            protoVecBuilder.setOffsets(ByteString.copyFrom(offsetsBuf));
        } else if (compactVec instanceof VarcharVec) {
            VarcharVec varcharVec = (VarcharVec) compactVec;
            valueBuf = serializeVarcharVector(protoVecBuilder, varcharVec);
            protoVecBuilder.setValues(ByteString.copyFrom(valueBuf));
        } else {
            // For fixed vector, only serialize value.
            valueBuf = JvmUtils.directBuffer(compactVec.getValuesBuf());
            // only serialize the data actually written
            valueBuf.limit(compactVec.getRealValueBufCapacityInBytes());
            protoVecBuilder.setValues(ByteString.copyFrom(valueBuf));
        }

        ByteBuffer valueNullsBuf = JvmUtils.directBuffer(compactVec.getValueNullsBuf());
        // only serialize the actual null size
        valueNullsBuf.limit(compactVec.getRealNullBufCapacityInBytes());
        VecBatchSerde.Vec protoVec = protoVecBuilder.setTypeExt(protoDataTypeExtBuild.build())
            .setVecEncoding(protoVecEncodingBuild.build()).setSize(compactVec.getSize())
            .setNulls(ByteString.copyFrom(valueNullsBuf)).build();

        if (compactVec != vec) {
            compactVec.close();
        }
        return protoVec;
    }

    private void setProtoDataTypeExt(VecBatchSerde.DataTypeExt.Builder protoDataTypeExtBuild, DataType dataType) {
        switch (dataType.getId()) {
            case OMNI_BYTE:
            case OMNI_INT:
            case OMNI_LONG:
            case OMNI_TIMESTAMP:
            case OMNI_SHORT:
            case OMNI_BOOLEAN:
            case OMNI_DOUBLE:
            case OMNI_FLOAT:
                break;
            case OMNI_DATE32:
                protoDataTypeExtBuild.setDateUnit(
                        VecBatchSerde.DataTypeExt.DateUnit.valueOf(((Date32DataType) dataType).getDateUnit().name()));
                break;
            case OMNI_DATE64:
                protoDataTypeExtBuild.setDateUnit(
                        VecBatchSerde.DataTypeExt.DateUnit.valueOf(((Date64DataType) dataType).getDateUnit().name()));
                break;
            case OMNI_VARCHAR:
                protoDataTypeExtBuild.setWidth(((VarcharDataType) dataType).getWidth());
                break;
            case OMNI_CHAR:
                protoDataTypeExtBuild.setWidth(((CharDataType) dataType).getWidth());
                break;
            case OMNI_VARBINARY:
                protoDataTypeExtBuild.setWidth(((VarBinaryDataType) dataType).getWidth());
                break;
            case OMNI_INTERVAL_DAY_TIME:
                protoDataTypeExtBuild.setDateUnit(VecBatchSerde.DataTypeExt.DateUnit.DAY);
                break;
            case OMNI_INTERVAL_MONTHS:
                protoDataTypeExtBuild.setDateUnit(VecBatchSerde.DataTypeExt.DateUnit.MILLI);
                break;
            case OMNI_DECIMAL64:
            case OMNI_DECIMAL128: {
                if (dataType instanceof DecimalDataType) {
                    protoDataTypeExtBuild.setScale(((DecimalDataType) dataType).getScale());
                    protoDataTypeExtBuild.setPrecision(((DecimalDataType) dataType).getPrecision());
                } else {
                    throw new IllegalStateException("Unexpected data type: " + dataType.getId());
                }
                break;
            }
            case OMNI_TIME32:
            case OMNI_TIME64:
                break;
            default:
                throw new IllegalStateException("Unexpected data type: " + dataType.getId());
        }
    }

    private Vec compactVec(Vec vec, int[] ids) {
        // original vec is dictionary vec
        if (ids != null) {
            return vec.copyPositions(ids, 0, ids.length);
        }
        // original vec
        return vec;
    }

    // For String types, copying is generally costly,
    // so we try to reuse the original Vec as much as possible.
    // We need to handle the offset case separately,
    // and generate Vec based on the slice characteristics.
    private ByteBuffer serializeVarcharVector(VecBatchSerde.Vec.Builder protoVecBuilder, VarcharVec varcharVec) {
        ByteBuffer valueBuf;
        ByteBuffer offsetBuf;
        int size = varcharVec.getSize();
        int startOffset = varcharVec.getValueOffset(0);
        int realOffsetBufCapacity = varcharVec.getRealOffsetBufCapacityInBytes();
        int realValueBufCapacity = varcharVec.getRealValueBufCapacityInBytes();
        if (startOffset > 0) {
            // For sliced varchar vector, offset the value base address and offsets to
            // ensure that the serialized value is correct.
            offsetBuf = ByteBuffer.allocate(realOffsetBufCapacity).order(ByteOrder.LITTLE_ENDIAN);
            for (int i = 0; i < size + 1; i++) {
                offsetBuf.putInt(varcharVec.getValueOffset(i) - startOffset);
            }
            offsetBuf.flip();
            protoVecBuilder.setOffsets(ByteString.copyFrom(offsetBuf));

            long valueBufAddress = varcharVec.getValuesBuf().getAddress() + startOffset;
            OmniBuffer omniValueBuf = OmniBufferFactory.create(valueBufAddress, realValueBufCapacity);
            valueBuf = JvmUtils.directBuffer(omniValueBuf);
            // only serialize the data actually written
            valueBuf.limit(realValueBufCapacity);
        } else {
            // For not sliced varchar vector, serialize value and offset.
            offsetBuf = JvmUtils.directBuffer(varcharVec.getOffsetsBuf());
            // only serialize the actual offset size
            offsetBuf.limit(realOffsetBufCapacity);
            protoVecBuilder.setOffsets(ByteString.copyFrom(offsetBuf));

            valueBuf = JvmUtils.directBuffer(varcharVec.getValuesBuf());
            // only serialize the data actually written
            valueBuf.limit(realValueBufCapacity);
        }
        return valueBuf;
    }

    @Override
    public VecBatch deserialize(byte[] bytes) {
        VecBatchSerde.VecBatch protoVecBatch;
        try {
            protoVecBatch = VecBatchSerde.VecBatch.parseFrom(bytes);
        } catch (Exception e) {
            throw new OmniRuntimeException(OmniErrorType.OMNI_INNER_ERROR, "deserialize failed." + e.getCause());
        }
        int vecCount = protoVecBatch.getVecCount();
        int rowCount = protoVecBatch.getRowCount();
        if (vecCount != protoVecBatch.getVectorsCount() || rowCount < 0) {
            throw invalidBatch("inconsistent batch dimensions");
        }
        Vec[] vecs = new Vec[vecCount];
        try {
            for (int i = 0; i < vecCount; i++) {
                VecBatchSerde.Vec column = protoVecBatch.getVectors(i);
                if (column.getSize() != rowCount) {
                    throw invalidBatch("column size differs from batch row count");
                }
                vecs[i] = buildVec(column);
            }
            return new VecBatch(vecs, rowCount);
        } catch (RuntimeException | Error failure) {
            closeAfterFailure(failure, vecs);
            throw failure;
        }
    }

    private static OmniRuntimeException invalidBatch(String reason) {
        return new OmniRuntimeException(OmniErrorType.OMNI_INNER_ERROR, "deserialize failed. " + reason);
    }

    private static void closeAfterFailure(Throwable failure, Vec... vectors) {
        for (Vec vector : vectors) {
            if (vector != null) {
                try {
                    vector.close();
                } catch (RuntimeException | Error cleanupFailure) {
                    failure.addSuppressed(cleanupFailure);
                }
            }
        }
    }

    private static void requireLength(ByteString bytes, long expected, String field) {
        if (bytes.size() != expected) {
            throw invalidBatch("incorrect " + field + " length");
        }
    }

    private static byte[] checkedBytes(ByteString bytes, OmniBuffer target, String field) {
        if (!bytes.isEmpty() && (target == null || bytes.size() > target.getCapacity())) {
            throw invalidBatch(field + " exceeds destination capacity");
        }
        return bytes.toByteArray();
    }

    private static long checkOffsets(ByteString bytes, int size, int payloadSize, boolean stringOffsets) {
        int width = stringOffsets ? Integer.BYTES : Long.BYTES;
        requireLength(bytes, ((long) size + 1) * width, "offsets");
        ByteBuffer offsets = bytes.asReadOnlyByteBuffer().order(ByteOrder.LITTLE_ENDIAN);
        long previous = 0;
        for (int i = 0; i <= size; i++) {
            long next = stringOffsets ? offsets.getInt() : offsets.getLong();
            // The writer rebases string offsets. Array and map offsets index the serialized child vectors.
            if (next < previous || next > payloadSize || (stringOffsets && i == 0 && next != 0)) {
                throw invalidBatch("offsets are outside the payload");
            }
            previous = next;
        }
        return previous;
    }

    private Vec buildVec(VecBatchSerde.Vec protoVec) {
        int encodingId = protoVec.getVecEncoding().getEncodingId();
        VecEncoding[] encodings = VecEncoding.values();
        int size = protoVec.getSize();
        if (encodingId < 0 || encodingId >= encodings.length || size < 0 || size > Integer.MAX_VALUE - 7) {
            throw invalidBatch("invalid vector encoding or size");
        }
        requireLength(protoVec.getNulls(), (size + 7L) / 8, "null bitmap");
        VecEncoding encoding = encodings[encodingId];
        if (encoding != VecEncoding.OMNI_VEC_ENCODING_FLAT) {
            return buildComplexVec(protoVec, encoding, size);
        }
        if (protoVec.getSubVectorsCount() != 0) {
            throw invalidBatch("flat vector has child vectors");
        }
        Vec vec = createFlatVec(size, protoVec.getTypeExt().getId(), protoVec);
        try {
            if (vec instanceof VarcharVec) {
                VarcharVec strings = (VarcharVec) vec;
                strings.setOffsetsBuf(checkedBytes(protoVec.getOffsets(), strings.getOffsetsBuf(), "offsets"));
            }
            if (!protoVec.getValues().isEmpty()) {
                vec.setValuesBuf(checkedBytes(protoVec.getValues(), vec.getValuesBuf(), "values"));
            }
            vec.setNullsBuf(checkedBytes(protoVec.getNulls(), vec.getValueNullsBuf(), "null bitmap"));
            return vec;
        } catch (RuntimeException | Error failure) {
            closeAfterFailure(failure, vec);
            throw failure;
        }
    }

    private Vec buildComplexVec(VecBatchSerde.Vec protoVec, VecEncoding encoding, int size) {
        int childCount = protoVec.getSubVectorsCount();
        long minimumChildSize = size;
        if (encoding == VecEncoding.OMNI_ENCODING_ARRAY || encoding == VecEncoding.OMNI_ENCODING_MAP) {
            int expected = encoding == VecEncoding.OMNI_ENCODING_ARRAY ? 1 : 2;
            if (childCount != expected) {
                throw invalidBatch("incorrect number of array or map children");
            }
            minimumChildSize = checkOffsets(protoVec.getOffsets(), size, Integer.MAX_VALUE, false);
        } else {
            requireLength(protoVec.getOffsets(), 0, "offsets");
            if (encoding == VecEncoding.OMNI_VEC_ENCODING_CONTAINER) {
                if ((long) childCount * Long.BYTES > Integer.MAX_VALUE) {
                    throw invalidBatch("container handle slots exceed destination capacity");
                }
            } else if (encoding != VecEncoding.OMNI_ENCODING_STRUCT) {
                throw invalidBatch("unsupported vector encoding " + encoding);
            }
        }
        // Historical container values hold raw handles. Reconstruct them from the child messages.
        if (encoding != VecEncoding.OMNI_VEC_ENCODING_CONTAINER) {
            requireLength(protoVec.getValues(), 0, "values");
        }

        Vec[] children = new Vec[childCount];
        DataType[] types = new DataType[childCount];
        Vec parent = null;
        try {
            for (int i = 0; i < childCount; i++) {
                VecBatchSerde.Vec child = protoVec.getSubVectors(i);
                if (child.getSize() < minimumChildSize) {
                    throw invalidBatch("vector child is shorter than the parent layout requires");
                }
                children[i] = buildVec(child);
                types[i] = children[i].getType();
            }

            switch (encoding) {
                case OMNI_ENCODING_ARRAY: {
                    ArrayVec array = new ArrayVec(new ArrayDataType(types[0]), size, true);
                    parent = array;
                    array.setOffsetsBuf(checkedBytes(protoVec.getOffsets(), array.getOffsetsBuf(), "offsets"));
                    array.addElements(children[0]);
                    children[0] = null;
                    break;
                }
                case OMNI_ENCODING_MAP: {
                    MapVec map = new MapVec(new MapDataType(types[0], types[1]), size, true);
                    parent = map;
                    map.setOffsetsBuf(checkedBytes(protoVec.getOffsets(), map.getOffsetsBuf(), "offsets"));
                    map.AddKeys(children[0]);
                    children[0] = null;
                    map.AddValues(children[1]);
                    children[1] = null;
                    break;
                }
                case OMNI_ENCODING_STRUCT: {
                    StructVec struct = new StructVec(new StructDataType(types), size, true);
                    parent = struct;
                    for (int i = 0; i < childCount; i++) {
                        struct.setChild(i, children[i]);
                        children[i] = null;
                    }
                    break;
                }
                case OMNI_VEC_ENCODING_CONTAINER: {
                    ContainerVec container = new ContainerVec(childCount, size, new long[0], types);
                    parent = container;
                    for (int i = 0; i < childCount; i++) {
                        container.set(i, children[i].getNativeVector());
                        children[i] = null;
                    }
                    return container; // Preserve the existing container null handling.
                }
                default:
                    throw invalidBatch("unsupported vector encoding " + encoding);
            }
            parent.setNullsBuf(checkedBytes(protoVec.getNulls(), parent.getValueNullsBuf(), "null bitmap"));
            return parent;
        } catch (RuntimeException | Error failure) {
            closeAfterFailure(failure, parent);
            closeAfterFailure(failure, children);
            throw failure;
        }
    }

    private static void checkFixedWidth(VecBatchSerde.Vec protoVec, int width) {
        requireLength(protoVec.getOffsets(), 0, "flat vector offsets");
        requireLength(protoVec.getValues(), (long) protoVec.getSize() * width, "values");
    }

    private Vec createFlatVec(int vecSize, VecBatchSerde.DataTypeExt.DataTypeId dataTypeId,
            VecBatchSerde.Vec protoVec) {
        Vec vec;
        switch (dataTypeId) {
            case OMNI_BYTE:
                checkFixedWidth(protoVec, Byte.BYTES);
                vec = new ByteVec(vecSize);
                break;
            case OMNI_INT:
            case OMNI_DATE32:
                checkFixedWidth(protoVec, Integer.BYTES);
                vec = new IntVec(vecSize);
                break;
            case OMNI_LONG:
            case OMNI_TIMESTAMP:
            case OMNI_DATE64:
            case OMNI_DECIMAL64:
                checkFixedWidth(protoVec, Long.BYTES);
                vec = new LongVec(vecSize);
                break;
            case OMNI_SHORT:
                checkFixedWidth(protoVec, Short.BYTES);
                vec = new ShortVec(vecSize);
                break;
            case OMNI_BOOLEAN:
                checkFixedWidth(protoVec, Byte.BYTES);
                vec = new BooleanVec(vecSize);
                break;
            case OMNI_FLOAT:
                checkFixedWidth(protoVec, Float.BYTES);
                vec = new FloatVec(vecSize);
                break;
            case OMNI_DOUBLE:
                checkFixedWidth(protoVec, Double.BYTES);
                vec = new DoubleVec(vecSize);
                break;
            case OMNI_VARBINARY:
            case OMNI_VARCHAR:
            case OMNI_CHAR:
                int valueBytes = protoVec.getValues().size();
                if (checkOffsets(protoVec.getOffsets(), vecSize, valueBytes, true) != valueBytes) {
                    throw invalidBatch("string offsets do not span the values");
                }
                vec = new VarcharVec(valueBytes, vecSize);
                break;
            case OMNI_DECIMAL128:
                checkFixedWidth(protoVec, 2 * Long.BYTES);
                vec = new Decimal128Vec(vecSize);
                break;
            default:
                throw invalidBatch("unsupported flat vector type " + dataTypeId);
        }
        return vec;
    }
}
