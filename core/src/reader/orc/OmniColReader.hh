/**
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef OMNI_COL_READER_HH
#define OMNI_COL_READER_HH

#include <string_view>

#include "orc/ColumnReader.hh"
#include "orc/MemoryPool.hh"
#include "orc/RLE.hh"
#include "orc/Type.hh"
#include "orc/io/InputStream.hh"
#include "OmniRLEv2.hh"
#include "orc/Int128.hh"
#include "OmniByteRLE.hh"
#include "reader/common/JulianGregorianRebase.h"

// Forward-declare OmniTaskMemoryPool to avoid pulling in the full pool header.
namespace omniruntime::mem { class OmniTaskMemoryPool; }

namespace omniruntime::reader {

    class OmniColumnReader: public ::orc::ColumnReader {
    public:
        OmniColumnReader(const ::orc::Type& type, ::orc::StripeStreams& stripe);

        virtual ~OmniColumnReader() {}

        // Per-task pool for vector allocations performed inside next() — set by
        // omniBuildReader and propagated to child readers. nullptr = no per-task
        // accounting (falls back to [[deprecated]] no-pool Vector ctor / nullBridge);
        // non-null = Vector<T>(numValues, taskPool_, dataTypeId) primary ctor.
        omniruntime::mem::OmniTaskMemoryPool *taskPool_ = nullptr;
        // Virtual so composite readers (Struct/List/Map) can override and
        // recursively stamp the pool onto their children — children are
        // constructed during the composite ctor BEFORE the parent reader's
        // SetTaskPool is called, so we cannot rely on construction-time
        // propagation alone.
        virtual void SetTaskPool(omniruntime::mem::OmniTaskMemoryPool *pool) { taskPool_ = pool; }

        /**
         * Skip number of specified rows.
         */
        virtual uint64_t skip(uint64_t numValues);

        /**
         * Read OmniVector in OmniTypeId, which contains specified rows.
         */
        virtual void next(
            omniruntime::vec::BaseVector *omniVector,
            uint64_t numValues,
            uint64_t *incomingNulls,
            int omniTypeId) {
            throw std::runtime_error("next() in base class should not be called");
        }

        /**
         * Seek to beginning of a row group in the current stripe
         * @param positions a list of PositionProviders storing the positions
         */
        virtual void seekToRowGroup(std::unordered_map<uint64_t, ::orc::PositionProvider> &positions);

        std::unique_ptr<OmniBooleanRleDecoder> notNullDecoder;
    };

    // Get default omni type from orc type.
    omniruntime::type::DataTypeId getDefaultOmniType(const ::orc::Type *type);

    class OmniStructColumnReader: public OmniColumnReader {
    private:
        std::vector<std::unique_ptr<ColumnReader>> children;
        const ::orc::Type *type_;

    public:
        OmniStructColumnReader(const ::orc::Type& type, ::orc::StripeStreams& stipe,
            common::JulianGregorianRebase *julianPtr);

        // Propagate the per-task pool to all child column readers.
        void SetTaskPool(omniruntime::mem::OmniTaskMemoryPool *pool) override;

        uint64_t skip(uint64_t numValues) override;

        /**
         * direct read VectorBatch in next
         * @param omniVecBatch the VectorBatch to push
         * @param numValues the numValues of VectorBatch
         * @param notNull the notNull array indicates value not null
         * @param baseTp the orc type
         * @param omniTypeId the omniTypeId to push
         */
        void next(void *&omniVecBatch, uint64_t numValues, char *notNull, const ::orc::Type& baseTp,
                  int* omniTypeId) override;

        /**
        * direct read VectorBatch in next
        * @param vec the vec to push
        * @param numValues the numValues of VectorBatch
        * @param incomingNulls the notNull array indicates value not null
        * @param omniTypeId the omniTypeId to push
        */
        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues,
                  uint64_t *incomingNulls, int omniTypeId) override;

        void seekToRowGroup(
                std::unordered_map<uint64_t, ::orc::PositionProvider>& positions) override;

    private:
        /**
         * direct read VectorBatch in next for omni
         * @param omniVecBatch the VectorBatch to push
         * @param numValues the numValues of VectorBatch
         * @param notNull the notNull array indicates value not null
         * @param baseTp the orc type
         * @param omniTypeId the omniTypeId to push
         */
        template<bool encoded>
        void nextInternal(std::vector<omniruntime::vec::BaseVector*> &vecs, uint64_t numValues, 
            uint64_t *incomingNulls, const ::orc::Type& baseTp, int* omniTypeId);
    };

    class OmniMapColumnReader: public OmniColumnReader {
    private:
        std::unique_ptr<ColumnReader> keyReader;
        std::unique_ptr<ColumnReader> valueReader;
        std::unique_ptr<OmniRleDecoderV2> rle;
        const orc::Type* orcType;

    public:
        OmniMapColumnReader(const orc::Type& type, orc::StripeStreams& stipe,
                            common::JulianGregorianRebase *julianPtr);

        // Propagate the per-task pool to both key and value readers.
        void SetTaskPool(omniruntime::mem::OmniTaskMemoryPool *pool) override;

        uint64_t skip(uint64_t numValues) override;

        /**
         * direct read VectorBatch in next
         * @param vec the vec to push
         * @param numValues the numValues of VectorBatch
         * @param incomingNulls the notNull array indicates value not null
         * @param omniTypeId the omniTypeId to push
         */
        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues,
                  uint64_t *incomingNulls, int omniTypeId) override;

        void seekToRowGroup(std::unordered_map<uint64_t, orc::PositionProvider>& positions) override;

    private:
        /**
         * direct read VectorBatch in next for omni
         * @param vec the vec to push
         * @param numValues the numValues of VectorBatch
         * @param incomingNulls the notNull array indicates value not null
         * @param omniTypeId the omniTypeId to push
         */
        template<bool encoded>
        void nextInternal(omniruntime::vec::BaseVector *vec, uint64_t numValues,
                          uint64_t *incomingNulls, int omniTypeId);
    };

    class OmniListColumnReader : public OmniColumnReader {
    private:
        std::unique_ptr<ColumnReader> child;
        std::unique_ptr<OmniRleDecoderV2> rle;
        const orc::Type* orcType;

    public:
        OmniListColumnReader(const orc::Type& type, orc::StripeStreams& stripe,
                             common::JulianGregorianRebase *julianPtr);

        // Propagate the per-task pool to the single child reader.
        void SetTaskPool(omniruntime::mem::OmniTaskMemoryPool *pool) override;

        uint64_t skip(uint64_t numValues) override;

        /**
         * direct read VectorBatch in next
         * @param omniVecBatch the VectorBatch to push
         * @param numValues the numValues of VectorBatch
         * @param notNull the notNull array indicates value not null
         * @param baseTp the orc type
         * @param omniTypeId the omniTypeId to push
         */
        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues, uint64_t *incomingNulls,
                  int omniTypeId) override;

        void seekToRowGroup(std::unordered_map<uint64_t, orc::PositionProvider>& positions) override;

    private:
        /**
         * direct read VectorBatch in next for omni
         * @param omniVecBatch the VectorBatch to push
         * @param numValues the numValues of VectorBatch
         * @param notNull the notNull array indicates value not null
         * @param baseTp the orc type
         * @param omniTypeId the omniTypeId to push
         */
        template<bool encoded>
        void nextInternal(omniruntime::vec::BaseVector *vec, uint64_t numValues, uint64_t *incomingNulls,
                          int omniTypeId);
    };

    class OmniBooleanColumnReader: public OmniColumnReader {
    protected:
        std::unique_ptr<OmniByteRleDecoder> rle;

    public:
        OmniBooleanColumnReader(const ::orc::Type& type, ::orc::StripeStreams& stipe);
        ~OmniBooleanColumnReader() override;

        uint64_t skip(uint64_t numValues) override;

        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues, 
            uint64_t *incomingNulls, int omniTypeId) override;

        void seekToRowGroup(std::unordered_map<uint64_t, ::orc::PositionProvider>& positions) override;
    };

    class OmniByteColumnReader: public OmniColumnReader {
    protected:
        std::unique_ptr<OmniByteRleDecoder> rle;

    public:
        OmniByteColumnReader(const ::orc::Type& type, ::orc::StripeStreams& stipe);
        ~OmniByteColumnReader() override;

        uint64_t skip(uint64_t numValues) override;

        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues, 
            uint64_t *incomingNulls, int omniTypeId) override;

        void seekToRowGroup(std::unordered_map<uint64_t, ::orc::PositionProvider>& positions) override;
    };

    class OmniIntegerColumnReader: public OmniColumnReader {
    protected:
        std::unique_ptr<OmniRleDecoderV2> rle;

    public:
        OmniIntegerColumnReader(const ::orc::Type& type, ::orc::StripeStreams& stripe);
        ~OmniIntegerColumnReader() override;

        uint64_t skip(uint64_t numValues) override;

        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues,
            uint64_t *incomingNulls, int omniTypeId) override;

        void seekToRowGroup(std::unordered_map<uint64_t, ::orc::PositionProvider>& positions) override;

        // Advance PRESENT by rowsToRead; write null bitmap into scratch (bit set = null).
        // Returns whether any null exists. No PRESENT stream: returns false, leaves scratch untouched.
        // nullsScratch must hold at least BitUtil::Nwords(rowsToRead) + 1 words.
        bool readNullsForBatch(uint64_t rowsToRead, uint64_t *nullsScratch);

        OmniRleDecoderV2 *dataDecoder() const { return rle.get(); }
    };

    class OmniTimestampColumnReader: public OmniColumnReader {
    public:
        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues, 
            uint64_t *incomingNulls, int omniTypeId) override;

        template <typename T>
        void nextByType(T *data, uint64_t numValues, uint64_t *nulls);

    private:
        std::unique_ptr<OmniRleDecoderV2> secondsRle;
        std::unique_ptr<OmniRleDecoderV2> nanoRle;
        const ::orc::Timezone& writerTimezone;
        const ::orc::Timezone& readerTimezone;
        const int64_t epochOffset;
        const bool sameTimezone;
        common::JulianGregorianRebase *julianPtr;

    public:
        OmniTimestampColumnReader(const ::orc::Type& type,
                                ::orc::StripeStreams& stripe,
                                bool isInstantType, common::JulianGregorianRebase *julianPtr);
        ~OmniTimestampColumnReader() override;

        uint64_t skip(uint64_t numValues) override;

        void seekToRowGroup(std::unordered_map<uint64_t, ::orc::PositionProvider>& positions) override;
    };

    class OmniDoubleColumnReader: public OmniColumnReader {
    public:
        OmniDoubleColumnReader(const ::orc::Type& type, ::orc::StripeStreams& stripe);
        ~OmniDoubleColumnReader() override;

        uint64_t skip(uint64_t numValues) override;

        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues, 
            uint64_t *incomingNulls, int omniTypeId) override;

        template <typename T>
        void nextByType(T *data, uint64_t numValues, uint64_t *nulls);

        void seekToRowGroup(
            std::unordered_map<uint64_t, ::orc::PositionProvider>& positions) override;

    private:
        std::unique_ptr<::orc::SeekableInputStream> inputStream;
        ::orc::TypeKind columnKind;
        const uint64_t bytesPerValue;
        const char *bufferPointer;
        const char *bufferEnd;

        unsigned char readByte() {
            if (bufferPointer == bufferEnd) {
                int length;
                if (!inputStream->Next
                    (reinterpret_cast<const void**>(&bufferPointer), &length)) {
                        throw ::orc::ParseError("bad read in DoubleColumnReader::next()");
                }
                bufferEnd = bufferPointer + length;
            }
            return static_cast<unsigned char>(*(bufferPointer++));
        }

        double readDouble() {
            if (bufferEnd - bufferPointer >= sizeof(double)) {
                const double *ptr = reinterpret_cast<const double *>(bufferPointer);
                bufferPointer += sizeof(double);
                return *ptr;
            }
            int64_t bits = 0;
            for (uint64_t i=0; i < 8; i++) {
                bits |= static_cast<int64_t>(readByte()) << (i*8);
            }
            double *result = reinterpret_cast<double*>(&bits);
            return *result;
        }

        double readFloat() {
            if (bufferEnd - bufferPointer >= sizeof(float)) {
                const float *ptr = reinterpret_cast<const float *>(bufferPointer);
                bufferPointer += sizeof(float);
                return *ptr;
            }
            int32_t bits = 0;
            for (uint64_t i=0; i < 4; i++) {
                bits |= readByte() << (i*8);
            }
            float *result = reinterpret_cast<float*>(&bits);
            return static_cast<double>(*result);
        }

    };

    class OmniFloatColumnReader: public OmniColumnReader {
    public:
        OmniFloatColumnReader(const orc::Type& type, orc::StripeStreams& stripe);
        ~OmniFloatColumnReader() override;

        uint64_t skip(uint64_t numValues) override;

        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues,
                  uint64_t *incomingNulls, int omniTypeId) override;

        template <typename T>
        void nextByType(T *data, uint64_t numValues, uint64_t *nulls);

        void seekToRowGroup(
                std::unordered_map<uint64_t, orc::PositionProvider>& positions) override;

    private:
        std::unique_ptr<orc::SeekableInputStream> inputStream;
        orc::TypeKind columnKind;
        const uint64_t bytesPerValue;
        const char *bufferPointer;
        const char *bufferEnd;

        unsigned char readByte() {
            if (bufferPointer == bufferEnd) {
                int length;
                if (!inputStream->Next
                        (reinterpret_cast<const void**>(&bufferPointer), &length)) {
                    throw orc::ParseError("bad read in FloatColumnReader::next()");
                }
                bufferEnd = bufferPointer + length;
            }
            return static_cast<unsigned char>(*(bufferPointer++));
        }

        float readFloat() {
            int32_t bits = 0;
            for (uint64_t i=0; i < 4; i++) {
                bits |= readByte() << (i*8);
            }
            float *result = reinterpret_cast<float*>(&bits);
            return static_cast<float>(*result);
        }
    };

    class OmniStringDictionaryColumnReader: public OmniColumnReader {
    public:
        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues, 
            uint64_t *incomingNulls, int omniTypeId) override;

        // Output dictionary-encoded strings as DictionaryVector (indices + shared dictionary).
        omniruntime::vec::BaseVector* nextAsDictionary(
            uint64_t numValues, uint64_t *incomingNulls, int omniTypeId);

        // Materialize dictionary ids as flat StringView values until DictionaryVector<StringView>
        // is supported. Distinct payloads are stored once per stripe; rows share that buffer.
        omniruntime::vec::BaseVector* nextAsStringView(uint64_t numValues, uint64_t *incomingNulls);

        private:
            std::shared_ptr<::orc::StringDictionary> dictionary;
            std::unique_ptr<OmniRleDecoderV2> rle;
            bool isChar = false;

            // ORC dictionary converted to Omni format; built once per stripe and shared across batches.
            void ensureOmniDictionary() const;
            mutable std::shared_ptr<omniruntime::vec::LargeStringContainer<std::string_view>> omniDict_;
            int32_t omniDictSize_ = 0;

            // ORC dictionary as flat StringView entries; built lazily once per stripe. StringView
            // output batches share its string buffer; the shared_ptr keeps that buffer alive even
            // after this reader is reset on stripe change (so batches never dangle).
            std::shared_ptr<omniruntime::vec::Vector<omniruntime::vec::StringView>> omniDictSV_;

        public:
            OmniStringDictionaryColumnReader(const ::orc::Type& type, ::orc::StripeStreams& stipe);
            ~OmniStringDictionaryColumnReader() override;

            uint64_t skip(uint64_t numValues) override;

            void seekToRowGroup(std::unordered_map<uint64_t, ::orc::PositionProvider>& positions) override;

            // Selective string projection: PRESENT + DATA(id) without full nextAsDictionary.
            bool readNullsForBatch(uint64_t rowsToRead, uint64_t *nullsScratch);
            OmniRleDecoderV2 *dataDecoder() const { return rle.get(); }

            int32_t GetOmniDictSize() const { return omniDictSize_; }
            std::shared_ptr<omniruntime::vec::LargeStringContainer<std::string_view>> GetOmniDict() const
            {
                ensureOmniDictionary();
                return omniDict_;
            }
            std::string_view GetOmniDictValue(int32_t id) const
            {
                ensureOmniDictionary();
                return omniDict_->GetValue(id);
            }
    };

    class OmniStringDirectColumnReader: public OmniColumnReader {
    public:
        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues, 
            uint64_t *incomingNulls, int omniTypeId) override;

    private:
        std::unique_ptr<OmniRleDecoderV2> lengthRle;
        std::unique_ptr<::orc::SeekableInputStream> blobStream;
        ::orc::DataBuffer<int64_t> lengthBuffer;
        ::orc::DataBuffer<char> blobBuffer;
        const char *lastBuffer;
        size_t lastBufferLength;
        bool isChar = false;

        /**
         * Compute the total length of the values.
         * @param lengths the array of lengths
         * @param nulls the bits of nulls flags
         * @param numValues the lengths of the arrays
         * @param maxBytes the maximum total length
         * @return the total number of bytes for the non-null values
         */
        size_t computeSize(const int64_t *lengths, const uint64_t *nulls, uint64_t numValues, size_t maxBytes);

    public:
        OmniStringDirectColumnReader(const ::orc::Type& type, ::orc::StripeStreams& stipe);
        ~OmniStringDirectColumnReader() override;

        uint64_t skip(uint64_t numValues) override;

        void seekToRowGroup(
                std::unordered_map<uint64_t, ::orc::PositionProvider>& positions) override;

        // Selective string projection helpers.
        bool readNullsForBatch(uint64_t rowsToRead, uint64_t *nullsScratch);
        OmniRleDecoderV2 *lengthDecoder() const { return lengthRle.get(); }
        bool isCharType() const { return isChar; }
        // Skip / read contiguous DATA bytes (respects lastBuffer_* window).
        void skipDataBytes(size_t bytes);
        void readDataBytes(size_t bytes, char *dest);
    };

    class OmniDecimal64ColumnReader: public OmniColumnReader {
    public:
        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues, 
            uint64_t *incomingNulls, int omniTypeId) override;

        public:
            static const uint32_t MAX_PRECISION_64 = 18;
            static const uint32_t MAX_PRECISION_128 = 38;
            static const int64_t POWERS_OF_TEN[MAX_PRECISION_64 + 1];
        
        protected:
            std::unique_ptr<::orc::SeekableInputStream> valueStream;
            int32_t precision;
            int32_t scale;
            const char* buffer;
            const char* bufferEnd;

            std::unique_ptr<OmniRleDecoderV2> scaleDecoder;

            /**
             * Read the valueStream for more bytes.
             */
            void readBuffer() {
                while (buffer == bufferEnd) {
                    int length;
                    if (!valueStream->Next(reinterpret_cast<const void**>(&buffer),
                                           &length)) {
                        throw ::orc::ParseError("Read past end of stream in Decimal64ColumnReader "+
                                         valueStream->getName());
                    }
                    bufferEnd = buffer + length;
                }
            }

            void readInt64(int64_t& value, int32_t currentScale) {
                value = 0;
                size_t offset = 0;
                while (true) {
                    readBuffer();
                    unsigned char ch = static_cast<unsigned char>(*(buffer++));
                    value |= static_cast<uint64_t>(ch & 0x7f) << offset;
                    offset += 7;
                    if (!(ch & 0x80)) {
                        break;
                    }
                }
                value = ::orc::unZigZag(static_cast<uint64_t>(value));
                if (scale > currentScale &&
                    static_cast<uint64_t>(scale - currentScale) <= MAX_PRECISION_64) {
                    value *= POWERS_OF_TEN[scale - currentScale];
                } else if (scale < currentScale &&
                           static_cast<uint64_t>(currentScale - scale) <= MAX_PRECISION_64) {
                    value /= POWERS_OF_TEN[currentScale - scale];
                } else if (scale != currentScale) {
                    throw ::orc::ParseError("Decimal scale out of range");
                }
            }

            void ReadValuesBatch(int64_t *data, int64_t numValues) {
                for (int i = 0; i < numValues; ++i) {
                    int64_t value = 0;
                    size_t offset = 0;
                    while (true) {
                        readBuffer();
                        unsigned char ch = static_cast<unsigned char>(*(buffer++));
                        value |= static_cast<uint64_t>(ch & 0x7f) << offset;
                        offset += 7;
                        if (!(ch & 0x80)) {
                            break;
                        }
                    }
                    data[i] = value;
                }
            }

            void UnScaleBatch(int64_t *data, int64_t *scales, int64_t numValues) {
                for (int i = 0; i < numValues; i++) {
                    int32_t currentScale = static_cast<int32_t>(scales[i]);
                    if (scale > currentScale &&
                        static_cast<uint64_t>(scale - currentScale) <= MAX_PRECISION_64) {
                        data[i] *= POWERS_OF_TEN[scale - currentScale];
                    } else if (scale < currentScale &&
                               static_cast<uint64_t>(currentScale - scale) <= MAX_PRECISION_64) {
                        data[i] /= POWERS_OF_TEN[currentScale - scale];
                    } else if (scale != currentScale) {
                        throw ::orc::ParseError("Decimal scale out of range");
                    }
                }
            }

        public:
            OmniDecimal64ColumnReader(const ::orc::Type& type, ::orc::StripeStreams& stipe);
            ~OmniDecimal64ColumnReader() override;
            
            uint64_t skip(uint64_t numValues) override;

            void seekToRowGroup(
                    std::unordered_map<uint64_t, ::orc::PositionProvider>& positions) override;
    };

    class OmniDecimal128ColumnReader : public OmniDecimal64ColumnReader {
    public:
        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues, 
            uint64_t *incomingNulls, int omniTypeId) override;

    public:
        OmniDecimal128ColumnReader(const ::orc::Type& type, ::orc::StripeStreams& stipe);
        ~OmniDecimal128ColumnReader() override;
    
    private:
        void readInt128(::orc::Int128& value, int32_t currentScale);
    };

    class OmniDecimalHive11ColumnReader : public OmniDecimal64ColumnReader {
    private:
    	bool throwOnOverflow;
    	std::ostream* errorStream;

    	bool readInt128(::orc::Int128& value, int32_t currentScale);

    public:
    	OmniDecimalHive11ColumnReader(const ::orc::Type& type, ::orc::StripeStreams& stipe);
    	~OmniDecimalHive11ColumnReader() override;

        void next(omniruntime::vec::BaseVector *vec, uint64_t numValues, 
            uint64_t *incomingNulls, int omniTypeId) override;
    };

    // The taskPool param is threaded by OrcRowReader from ReaderOptions::GetTaskPool()
    // down to every leaf ColumnReader. The returned reader has SetTaskPool() invoked
    // before return; recursive child constructions inherit the same pool. nullptr is
    // permitted for legacy or standalone test paths.
    std::unique_ptr<::orc::ColumnReader> omniBuildReader(const ::orc::Type& type,
                                                    ::orc::StripeStreams& stripe,
                                                    common::JulianGregorianRebase *julianPtr,
                                                    omniruntime::mem::OmniTaskMemoryPool *taskPool = nullptr);

    void scaleInt128(::orc::Int128& value, uint32_t scale, uint32_t currentScale);

    void omniUnZigZagInt128(::orc::Int128& value);
}

#endif
