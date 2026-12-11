/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2025. All rights reserved.
 * Description: JNI Operator Factory Source File
 */

#include <stdexcept>
#include <string>
#include <type_traits>
#include "jni_operator_factory.h"
#include "operator/operator_factory.h"
#include "operator/sort/sort.h"
#include "operator/sort/sort_expr.h"
#include "operator/aggregation/aggregator/aggregator_util.h"
#include "operator/aggregation/group_aggregation.h"
#include "operator/aggregation/group_aggregation_expr.h"
#include "operator/aggregation/non_group_aggregation.h"
#include "operator/aggregation/non_group_aggregation_expr.h"
#include "operator/filter/filter_and_project.h"
#include "codegen/bloom_filter.h"
#include "operator/window/window.h"
#include "operator/join/hash_builder.h"
#include "operator/join/lookup_join.h"
#include "operator/join/hash_builder_expr.h"
#include "operator/join/lookup_join_expr.h"
#include "operator/join/lookup_outer_join.h"
#include "operator/join/lookup_outer_join_expr.h"
#include "operator/join/sortmergejoin/sort_merge_join_expr.h"
#include "operator/join/sortmergejoin/sort_merge_join_expr_v3.h"
#include "operator/topn/topn.h"
#include "operator/topn/topn_expr.h"
#include "operator/topnsort/topn_sort_expr.h"
#include "operator/union/union.h"
#include "operator/window/window_expr.h"
#include "operator/window/window_group_limit_expr.h"
#include "operator/limit/limit.h"
#include "operator/limit/distinct_limit.h"
#include "operator/config/operator_config.h"
#include "util/config_util.h"
#include "config.h"
#include "jni_common_def.h"
#include "expression/expr_verifier.h"
#include "operator/join/nest_loop_join_builder.h"
#include "operator/join/nest_loop_join_lookup.h"


using namespace omniruntime::op;
using namespace omniruntime::expressions;
using namespace std;

static jsize RequiredArrayLength(JNIEnv *env, jarray array)
{
    if (array == nullptr) {
        throw std::invalid_argument("Missing factory argument array");
    }
    return env->GetArrayLength(array);
}

static std::string ReadFactoryString(JNIEnv *env, jstring value)
{
    if (value == nullptr) {
        throw std::invalid_argument("Missing factory argument string");
    }
    const char *chars = env->GetStringUTFChars(value, nullptr);
    if (chars == nullptr) {
        throw std::runtime_error("Could not acquire JNI string");
    }
    auto release = [env, value](const char *data) { env->ReleaseStringUTFChars(value, data); };
    std::unique_ptr<const char, decltype(release)> pinned(chars, release);
    return std::string(chars);
}

static std::string ReadFactoryString(JNIEnv *env, jobjectArray array, jsize index, bool optional = false)
{
    auto entry = static_cast<jstring>(env->GetObjectArrayElement(array, index));
    auto release = [env](jobject value) { env->DeleteLocalRef(value); };
    std::unique_ptr<std::remove_pointer_t<jstring>, decltype(release)> local(entry, release);
    return optional && entry == nullptr && !env->ExceptionCheck() ? std::string() : ReadFactoryString(env, entry);
}

static std::vector<int32_t> GetColumnsFromExpressions(JNIEnv *env, jobjectArray expressions)
{
    const auto length = RequiredArrayLength(env, expressions);
    std::vector<int32_t> columns(length);
    for (jsize i = 0; i < length; ++i) {
        const auto reference = ReadFactoryString(env, expressions, i);
        if (reference.size() < 2 || reference.front() != '#') {
            throw std::invalid_argument("Expected column reference #<index>");
        }
        const char first = reference[1];
        if (first != '-' && (first < '0' || first > '9')) {
            throw std::invalid_argument("Invalid column reference");
        }
        size_t parsed = 0;
        columns[i] = std::stoi(reference.substr(1), &parsed);
        if (parsed != reference.size() - 1 || columns[i] < 0) {
            throw std::invalid_argument("Invalid column reference");
        }
    }
    return columns;
}

template <typename Array, typename Element>
static std::vector<Element> ReadFactoryArray(JNIEnv *env, Array array,
    void (JNIEnv::*readRegion)(Array, jsize, jsize, Element *), jsize expectedLength = -1)
{
    const auto length = RequiredArrayLength(env, array);
    if (expectedLength >= 0 && length != expectedLength) {
        throw std::invalid_argument("Inconsistent factory argument lengths");
    }
    std::vector<Element> values(length);
    if (length != 0) {
        (env->*readRegion)(array, 0, length, values.data());
        if (env->ExceptionCheck()) {
            throw std::runtime_error("Could not read JNI factory array");
        }
    }
    return values;
}

static std::vector<jint> ReadFactoryInts(JNIEnv *env, jintArray array, jsize expectedLength = -1)
{
    return ReadFactoryArray(env, array, &JNIEnv::GetIntArrayRegion, expectedLength);
}

static std::vector<uint32_t> ReadAggregationInts(JNIEnv *env, jintArray array)
{
    const auto values = ReadFactoryInts(env, array);
    return std::vector<uint32_t>(values.begin(), values.end());
}

static std::vector<bool> ReadFactoryBools(JNIEnv *env, jbooleanArray array)
{
    const auto values = ReadFactoryArray(env, array, &JNIEnv::GetBooleanArrayRegion);
    return std::vector<bool>(values.begin(), values.end());
}

static void CheckColumnIndices(const std::vector<int32_t> &columns, int32_t size)
{
    for (auto column : columns) {
        if (column < 0 || column >= size) {
            throw std::invalid_argument("Column index exceeds the source schema");
        }
    }
}

static size_t RequiredAggregationInputs(const std::vector<uint32_t> &functions, const std::vector<bool> &inputRaws)
{
    size_t count = 0;
    for (size_t i = 0; i < functions.size(); ++i) {
        if (functions[i] != OMNI_AGGREGATION_TYPE_COUNT_ALL || !inputRaws[i]) {
            ++count;
        }
    }
    return count;
}

void GetExpressions(JNIEnv *env, jobjectArray jExpressions, std::string *expressions, int32_t expressionCount)
{
    for (int32_t i = 0; i < expressionCount; i++) {
        auto jExpression = static_cast<jstring>(env->GetObjectArrayElement(jExpressions, i));
        auto key = env->GetStringUTFChars(jExpression, JNI_FALSE);
        expressions[i] = key;
        env->ReleaseStringUTFChars(jExpression, key);
    }
}

void GetExprsFromJson(const string *keysArr, jint keyCount, std::vector<omniruntime::expressions::Expr *> &expressions)
{
    for (int32_t i = 0; i < keyCount; i++) {
        auto jsonExpression = nlohmann::json::parse(keysArr[i]);
        auto expression = JSONParser::ParseJSON(jsonExpression);
        if (expression == nullptr) {
            Expr::DeleteExprs(expressions);
            throw omniruntime::exception::OmniException("EXPRESSION_NOT_SUPPORT",
                "The expression is not supported yet: " + jsonExpression.dump());
        }
        expressions.push_back(expression);
    }
}

struct FactoryExpressionList {
    std::vector<Expr *> keys;

    ~FactoryExpressionList()
    {
        Expr::DeleteExprs(keys);
    }
};

struct AggregationExpressions {
    FactoryExpressionList groups;
    std::vector<std::vector<Expr *>> inputs;
    std::vector<Expr *> filters;

    ~AggregationExpressions()
    {
        Expr::DeleteExprs(inputs);
        Expr::DeleteExprs(filters);
    }
};

static Expr *ParseFactoryExpression(const nlohmann::json &json)
{
    auto *expr = JSONParser::ParseJSON(json);
    if (expr == nullptr) {
        throw omniruntime::exception::OmniException("EXPRESSION_NOT_SUPPORT",
            "The expression is not supported yet: " + json.dump());
    }
    return expr;
}

static void ReadFactoryExpressions(JNIEnv *env, jobjectArray array, FactoryExpressionList &expressions)
{
    const auto count = RequiredArrayLength(env, array);
    expressions.keys.resize(count);
    for (jsize i = 0; i < count; ++i) {
        expressions.keys[i] = ParseFactoryExpression(nlohmann::json::parse(ReadFactoryString(env, array, i)));
    }
}

static void ReadAggregationExpressions(JNIEnv *env, jobjectArray groups, jobjectArray inputs, jobjectArray filters,
    size_t functionCount, AggregationExpressions &result)
{
    const auto inputCount = RequiredArrayLength(env, inputs);
    const auto filterCount = RequiredArrayLength(env, filters);
    ReadFactoryExpressions(env, groups, result.groups);
    result.inputs.resize(inputCount);
    for (jsize i = 0; i < inputCount; ++i) {
        auto items = nlohmann::json::parse(ReadFactoryString(env, inputs, i));
        auto &expressions = result.inputs[i];
        expressions.resize(items.size(), nullptr);
        size_t index = 0;
        for (const auto &item : items) {
            // JsonUtils encodes each expression as a string inside the array.
            expressions[index++] = ParseFactoryExpression(nlohmann::json::parse(item.get<std::string>()));
        }
    }
    if (filterCount == 0) {
        return;
    }
    result.filters.resize(functionCount, nullptr);
    for (jsize i = 0; i < filterCount; ++i) {
        const auto filter = ReadFactoryString(env, filters, i, true);
        if (filter.empty()) {
            continue;
        }
        if (static_cast<size_t>(i) >= functionCount) {
            throw std::invalid_argument("Aggregation filter has no corresponding function");
        }
        result.filters[i] = ParseFactoryExpression(nlohmann::json::parse(filter));
    }
}

struct AggregationFactoryArguments {
    AggregationFactoryArguments(JNIEnv *env, jobjectArray groups, jobjectArray inputs, jobjectArray filters,
        jstring sourceType, jintArray functionIds, jintArray masks, jobjectArray outputType,
        jbooleanArray rawFlags, jbooleanArray partialFlags, jstring operatorConfig)
        : sourceTypes(Deserialize(ReadFactoryString(env, sourceType).c_str())),
          config(OperatorConfig::DeserializeOperatorConfig(ReadFactoryString(env, operatorConfig))),
          functions(ReadAggregationInts(env, functionIds)), maskColumns(ReadAggregationInts(env, masks)),
          inputRaws(ReadFactoryBools(env, rawFlags)), outputPartials(ReadFactoryBools(env, partialFlags))
    {
        const auto count = functions.size();
        if (maskColumns.size() != count || inputRaws.size() != count || outputPartials.size() != count ||
            static_cast<size_t>(RequiredArrayLength(env, outputType)) != count ||
            static_cast<size_t>(RequiredArrayLength(env, inputs)) < RequiredAggregationInputs(functions, inputRaws)) {
            throw std::invalid_argument("Inconsistent expression aggregation argument lengths");
        }
        outputTypes.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            outputTypes.push_back(Deserialize(ReadFactoryString(env, outputType, static_cast<jsize>(i)).c_str()));
        }
        ReadAggregationExpressions(env, groups, inputs, filters, count, expressions);
    }

    DataTypes sourceTypes;
    OperatorConfig config;
    std::vector<uint32_t> functions;
    std::vector<uint32_t> maskColumns;
    std::vector<bool> inputRaws;
    std::vector<bool> outputPartials;
    std::vector<DataTypes> outputTypes;
    AggregationExpressions expressions;
};

/*
 * Class:     nova_hetu_omniruntime_operator_OmniOperatorFactory
 * Method:    createOperatorNative
 * Signature: (J)JJ
 */
JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_operator_OmniOperatorFactory_createOperatorNative(JNIEnv *env,
    jobject jObj, jlong jNativeFactoryObj)
{
    auto operatorFactory = (OperatorFactory *)jNativeFactoryObj;
    omniruntime::op::Operator *nativeOperator = nullptr;

    JNI_METHOD_START
    nativeOperator = operatorFactory->CreateOperator();
    if (nativeOperator == nullptr) {
        throw omniruntime::exception::OmniException("CREATE_OPERATOR_FAILED",
            "return a null pointer when creating operator");
    }
    JNI_METHOD_END(0L)

    return reinterpret_cast<intptr_t>(static_cast<void *>(nativeOperator));
}

/*
 * Return an HashAggregationFactory object address.
 */
JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_aggregator_OmniHashAggregationOperatorFactory_createHashAggregationOperatorFactory(
    JNIEnv *env, jclass jObj, jobjectArray jGroupByChannel, jstring jGroupByType, jobjectArray jAggChannel,
    jstring jAggType, jintArray jAggFuncType, jintArray jMaskCols, jstring jOutPutTye, jboolean inputRaw,
    jboolean outputPartial, jstring jOperatorConfig)
{
    JNI_METHOD_START
    const auto groups = GetColumnsFromExpressions(env, jGroupByChannel);
    const auto inputs = GetColumnsFromExpressions(env, jAggChannel);
    auto groupTypes = Deserialize(ReadFactoryString(env, jGroupByType).c_str());
    auto inputTypes = Deserialize(ReadFactoryString(env, jAggType).c_str());
    auto outputTypes = Deserialize(ReadFactoryString(env, jOutPutTye).c_str());
    auto config = OperatorConfig::DeserializeOperatorConfig(ReadFactoryString(env, jOperatorConfig).c_str());

    std::vector<uint32_t> groupColumns(groups.begin(), groups.end());
    std::vector<uint32_t> inputColumns(inputs.begin(), inputs.end());
    auto functions = ReadAggregationInts(env, jAggFuncType);
    auto maskColumns = ReadAggregationInts(env, jMaskCols);
    std::vector<bool> inputRaws(functions.size(), inputRaw);
    std::vector<bool> outputPartials(functions.size(), outputPartial);
    const auto requiredInputs = RequiredAggregationInputs(functions, inputRaws);
    if (groups.size() != static_cast<size_t>(groupTypes.GetSize()) || requiredInputs > inputs.size() ||
        requiredInputs > static_cast<size_t>(inputTypes.GetSize()) || maskColumns.size() != functions.size() ||
        static_cast<size_t>(outputTypes.GetSize()) != functions.size()) {
        throw std::invalid_argument("Inconsistent grouped aggregation argument lengths");
    }
    auto inputColumnsByFunction = AggregatorUtil::WrapWithVector(inputColumns);
    auto inputTypesByFunction = AggregatorUtil::WrapWithVector(inputTypes);
    auto outputTypesByFunction = AggregatorUtil::WrapWithVector(outputTypes);
    auto factory = std::make_unique<HashAggregationOperatorFactory>(groupColumns, groupTypes, inputColumnsByFunction,
        inputTypesByFunction, outputTypesByFunction, functions, maskColumns, inputRaws, outputPartials, config);
    factory->Init();
    return reinterpret_cast<jlong>(factory.release());
    JNI_METHOD_END(0L)
}

/*
 * Return an AggregationFactory object address.
 */
JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_aggregator_OmniAggregationOperatorFactory_createAggregationOperatorFactory(
    JNIEnv *env, jclass jObj, jstring jSourceTypes, jintArray jAggFuncTypes, jintArray jAggInputCols,
    jintArray jMaskCols, jstring jAggOutputTypes, jboolean inputRaw, jboolean outputPartial)
{
    JNI_METHOD_START
    auto sourceTypes = Deserialize(ReadFactoryString(env, jSourceTypes).c_str());
    auto outputTypes = Deserialize(ReadFactoryString(env, jAggOutputTypes).c_str());
    const auto inputs = ReadFactoryInts(env, jAggInputCols);
    CheckColumnIndices(inputs, sourceTypes.GetSize());

    std::vector<uint32_t> inputColumns(inputs.begin(), inputs.end());
    auto functions = ReadAggregationInts(env, jAggFuncTypes);
    auto maskColumns = ReadAggregationInts(env, jMaskCols);
    std::vector<bool> inputRaws(functions.size(), inputRaw);
    std::vector<bool> outputPartials(functions.size(), outputPartial);
    if (RequiredAggregationInputs(functions, inputRaws) > inputs.size() || maskColumns.size() != functions.size() ||
        static_cast<size_t>(outputTypes.GetSize()) != functions.size()) {
        throw std::invalid_argument("Inconsistent aggregation argument lengths");
    }
    auto inputColumnsByFunction = AggregatorUtil::WrapWithVector(inputColumns);
    auto outputTypesByFunction = AggregatorUtil::WrapWithVector(outputTypes);
    auto factory = std::make_unique<AggregationOperatorFactory>(sourceTypes, functions, inputColumnsByFunction,
        maskColumns, outputTypesByFunction, inputRaws, outputPartials);
    factory->Init();
    return reinterpret_cast<jlong>(factory.release());
    JNI_METHOD_END(0L)
}

/*
 * Class:     nova_hetu_omniruntime_operator_sort_OmniSortOperatorFactory
 * Method:    createSortOperatorFactory
 * Signature: (Ljava/lang/String;[I[Ljava/lang/String;[I[IJLjava/lang/String;)J
 */
JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_operator_sort_OmniSortOperatorFactory_createSortOperatorFactory(
    JNIEnv *env, jclass jObj, jstring jSourceTypes, jintArray jOutputCols, jobjectArray jSortCols,
    jintArray jAscendings, jintArray jNullFirsts, jstring jOperatorConfig)
{
    JNI_METHOD_START
    auto sourceTypes = Deserialize(ReadFactoryString(env, jSourceTypes).c_str());
    auto output = ReadFactoryInts(env, jOutputCols);
    auto keys = GetColumnsFromExpressions(env, jSortCols);
    const auto keyCount = static_cast<jsize>(keys.size());
    auto ascending = ReadFactoryInts(env, jAscendings, keyCount);
    auto nullsFirst = ReadFactoryInts(env, jNullFirsts, keyCount);
    CheckColumnIndices(output, sourceTypes.GetSize());
    CheckColumnIndices(keys, sourceTypes.GetSize());
    auto config = OperatorConfig::DeserializeOperatorConfig(ReadFactoryString(env, jOperatorConfig).c_str());
    auto *factory = new SortOperatorFactory(sourceTypes, std::move(output), std::move(keys),
        std::move(ascending), std::move(nullsFirst), std::move(config));
    return reinterpret_cast<jlong>(factory);
    JNI_METHOD_END(0L)
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_window_OmniWindowOperatorFactory_createWindowOperatorFactory(JNIEnv *env,
    jobject jObj, jstring jSourceTypes, jintArray jOutputChannels, jintArray jWindowFunction,
    jintArray jPartitionChannels, jintArray JPreGroupedChannels, jintArray jSortChannels, jintArray jSortOrder,
    jintArray jSortNullFirsts, jint preSortedChannelPrefix, jint expectedPositions, jintArray jArgumentChannels,
    jstring jWindowFunctionReturnType, jintArray jWindowFrameTypes, jintArray jWindowFrameStartTypes,
    jintArray jWindowFrameStartChannels, jintArray jWindowFrameEndTypes, jintArray jWindowFrameEndChannels,
    jstring jOperatorConfig)
{
    auto sourceTypesCharPtr = env->GetStringUTFChars(jSourceTypes, JNI_FALSE);
    jint *outputChannels = env->GetIntArrayElements(jOutputChannels, JNI_FALSE);
    jint *windowFunction = env->GetIntArrayElements(jWindowFunction, JNI_FALSE);
    jint *partitionChannels = env->GetIntArrayElements(jPartitionChannels, JNI_FALSE);
    jint *preGroupedChannels = env->GetIntArrayElements(JPreGroupedChannels, JNI_FALSE);
    jint *sortChannels = env->GetIntArrayElements(jSortChannels, JNI_FALSE);
    jint *sortOrder = env->GetIntArrayElements(jSortOrder, JNI_FALSE);
    jint *sortNullFirsts = env->GetIntArrayElements(jSortNullFirsts, JNI_FALSE);
    jint *argumentChannels = env->GetIntArrayElements(jArgumentChannels, JNI_FALSE);
    jint *windowFrameTypes = env->GetIntArrayElements(jWindowFrameTypes, JNI_FALSE);
    jint *windowFrameStartTypes = env->GetIntArrayElements(jWindowFrameStartTypes, JNI_FALSE);
    jint *windowFrameStartChannels = env->GetIntArrayElements(jWindowFrameStartChannels, JNI_FALSE);
    jint *windowFrameEndTypes = env->GetIntArrayElements(jWindowFrameEndTypes, JNI_FALSE);
    jint *windowFrameEndChannels = env->GetIntArrayElements(jWindowFrameEndChannels, JNI_FALSE);

    auto windowFunctionReturnTypeCharPtr = env->GetStringUTFChars(jWindowFunctionReturnType, JNI_FALSE);

    auto inputDataTypes = Deserialize(sourceTypesCharPtr);
    auto outputDataTypes = Deserialize(windowFunctionReturnTypeCharPtr);
    env->ReleaseStringUTFChars(jSourceTypes, sourceTypesCharPtr);
    env->ReleaseStringUTFChars(jWindowFunctionReturnType, windowFunctionReturnTypeCharPtr);

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    jint outputColsCount = env->GetArrayLength(jOutputChannels);
    jint windowFunctionCount = env->GetArrayLength(jWindowFunction);
    jint partitionCount = env->GetArrayLength(jPartitionChannels);
    jint preGroupedCount = env->GetArrayLength(JPreGroupedChannels);
    jint sortColCount = env->GetArrayLength(jSortChannels);
    jint argumentChannelsCount = env->GetArrayLength(jArgumentChannels);

    std::vector<DataTypePtr> allTypesVec;
    allTypesVec.insert(allTypesVec.end(), inputDataTypes.Get().begin(), inputDataTypes.Get().end());
    allTypesVec.insert(allTypesVec.end(), outputDataTypes.Get().begin(), outputDataTypes.Get().end());

    DataTypes allTypes(allTypesVec);

    WindowOperatorFactory *windowOperatorFactory = nullptr;
    JNI_METHOD_START
    windowOperatorFactory = WindowOperatorFactory::CreateWindowOperatorFactory(inputDataTypes, outputChannels,
        outputColsCount, windowFunction, windowFunctionCount, partitionChannels, partitionCount, preGroupedChannels,
        preGroupedCount, sortChannels, sortOrder, sortNullFirsts, sortColCount, preSortedChannelPrefix,
        expectedPositions, allTypes, argumentChannels, argumentChannelsCount, windowFrameTypes, windowFrameStartTypes,
        windowFrameStartChannels, windowFrameEndTypes, windowFrameEndChannels, operatorConfig);
    JNI_METHOD_END(0L)
    windowOperatorFactory->Init();

    env->ReleaseIntArrayElements(jOutputChannels, outputChannels, 0);
    env->ReleaseIntArrayElements(jWindowFunction, windowFunction, 0);
    env->ReleaseIntArrayElements(jPartitionChannels, partitionChannels, 0);
    env->ReleaseIntArrayElements(JPreGroupedChannels, preGroupedChannels, 0);
    env->ReleaseIntArrayElements(jSortChannels, sortChannels, 0);
    env->ReleaseIntArrayElements(jSortOrder, sortOrder, 0);
    env->ReleaseIntArrayElements(jSortNullFirsts, sortNullFirsts, 0);
    env->ReleaseIntArrayElements(jWindowFrameTypes, windowFrameTypes, 0);
    env->ReleaseIntArrayElements(jWindowFrameStartTypes, windowFrameStartTypes, 0);
    env->ReleaseIntArrayElements(jWindowFrameStartChannels, windowFrameStartChannels, 0);
    env->ReleaseIntArrayElements(jWindowFrameEndTypes, windowFrameEndTypes, 0);
    env->ReleaseIntArrayElements(jWindowFrameEndChannels, windowFrameEndChannels, 0);
    return reinterpret_cast<intptr_t>(static_cast<void *>(windowOperatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_topn_OmniTopNOperatorFactory_createTopNOperatorFactory(JNIEnv *env, jclass jObj,
    jstring jSourceTypes, jint jN, jint jOffset, jobjectArray jSortCols, jintArray jSortAsc, jintArray jSortNullFirsts)
{
    JNI_METHOD_START
    auto sourceTypes = Deserialize(ReadFactoryString(env, jSourceTypes).c_str());
    auto keys = GetColumnsFromExpressions(env, jSortCols);
    const auto keyCount = static_cast<jsize>(keys.size());
    auto ascending = ReadFactoryInts(env, jSortAsc, keyCount);
    auto nullsFirst = ReadFactoryInts(env, jSortNullFirsts, keyCount);
    CheckColumnIndices(keys, sourceTypes.GetSize());
    auto *factory = new TopNOperatorFactory(sourceTypes, jN, jOffset, std::move(keys), std::move(ascending),
        std::move(nullsFirst), keyCount);
    return reinterpret_cast<jlong>(factory);
    JNI_METHOD_END(0L)
}

static bool CheckExpressionSupported(bool skipVerify, Expr *filterExpr)
{
    if (!skipVerify) {
        ExprVerifier verifier;
        if (!verifier.VisitExpr(*filterExpr)) {
#ifdef DEBUG
            std::cout << "The filter expression is not supported: " << std::endl;
            ExprPrinter p;
            filterExpr->Accept(p);
            std::cout << std::endl;
#endif
            LogWarn("Verifier failed");
            return false;
        }
    }
    return true;
}

static bool CheckExpressionsSupported(bool skipVerify, const std::vector<Expr *> &projectExprs)
{
    if (!skipVerify) {
        auto exprSize = projectExprs.size();
        ExprVerifier verifier;
        for (size_t i = 0; i < exprSize; i++) {
            if (!verifier.VisitExpr(*projectExprs[i])) {
#ifdef DEBUG
                std::cout << "The " << i << "-th project expression is not supported: " << std::endl;
                ExprPrinter p;
                projectExprs[i]->Accept(p);
                std::cout << std::endl;
#endif
                LogWarn("Verifier failed");
                return false;
            }
        }
    }
    return true;
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_filter_OmniFilterAndProjectOperatorFactory_createFilterAndProjectOperatorFactory(
    JNIEnv *env, jclass jObj, jstring jInputTypes, jint jInputLength, jstring jExpression, jobjectArray jProjections,
    jint jProjectLength, jint jParseFormat, jstring jOperatorConfig)
{
    auto expressionCharPtr = env->GetStringUTFChars(jExpression, JNI_FALSE);
    std::string filterExpression = std::string(expressionCharPtr);
    auto inputTypesCharPtr = env->GetStringUTFChars(jInputTypes, JNI_FALSE);
    auto inputDataTypes = Deserialize(inputTypesCharPtr);
    env->ReleaseStringUTFChars(jInputTypes, inputTypesCharPtr);
    env->ReleaseStringUTFChars(jExpression, expressionCharPtr);
    auto inputLength = (int32_t)jInputLength;

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    auto overflowConfig = operatorConfig.GetOverflowConfig();
    std::unordered_map<std::string, std::string> configs = {};
    configs[config::QueryConfig::KIsOverFlowASNull] = overflowConfig->IsOverflowAsNull() ? "true" : "false";
    config::QueryConfig queryConfig(configs);
    bool isSkipVerify = operatorConfig.IsSkipVerify();
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    auto parseFormat = static_cast<ParserFormat>((int8_t)jParseFormat);
    std::string projectExpressions[jProjectLength];
    GetExpressions(env, jProjections, projectExpressions, jProjectLength);

    std::vector<omniruntime::expressions::Expr *> projectExprs;
    omniruntime::expressions::Expr *filterExpr = nullptr;
    if (parseFormat == JSON) {
        JNI_METHOD_START
        auto filterJsonExpr = nlohmann::json::parse(filterExpression);
        filterExpr = JSONParser::ParseJSON(filterJsonExpr);
        JNI_METHOD_END(0L)
        JNI_METHOD_START
        nlohmann::json jsonProjectExprs[jProjectLength];
        for (int32_t i = 0; i < jProjectLength; i++) {
            jsonProjectExprs[i] = nlohmann::json::parse(projectExpressions[i]);
        }
        projectExprs = JSONParser::ParseJSON(jsonProjectExprs, jProjectLength);
        JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, { filterExpr })
    } else {
        Parser parser;
        JNI_METHOD_START
        filterExpr = parser.ParseRowExpression(filterExpression, inputDataTypes, inputLength);
        JNI_METHOD_END(0L)
        JNI_METHOD_START
        projectExprs = parser.ParseExpressions(projectExpressions, jProjectLength, inputDataTypes);
        JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, { filterExpr })
    }
    if (filterExpr == nullptr || (projectExprs.size() != static_cast<size_t>(jProjectLength))) {
        delete filterExpr;
        Expr::DeleteExprs(projectExprs);
        return 0;
    }

    if (!CheckExpressionSupported(isSkipVerify, filterExpr)) {
        delete filterExpr;
        Expr::DeleteExprs(projectExprs);
        return 0;
    }
    if (!CheckExpressionsSupported(isSkipVerify, projectExprs)) {
        delete filterExpr;
        Expr::DeleteExprs(projectExprs);
        return 0;
    }

    FilterAndProjectOperatorFactory *factory = nullptr;
    auto exprEvaluator = std::make_shared<
        ExpressionEvaluator>(filterExpr, projectExprs, inputDataTypes, queryConfig);
    if (!exprEvaluator->IsSupportedExpr()) {
        return 0;
    }

    factory = new FilterAndProjectOperatorFactory(std::move(exprEvaluator));

    return reinterpret_cast<intptr_t>(static_cast<void *>(factory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_project_OmniProjectOperatorFactory_createProjectOperatorFactory(JNIEnv *env,
    jclass jobj, jstring jInputTypes, jint jInputLength, jobjectArray jExprs, jint jExprsLength, jint jParseFormat,
    jstring jOperatorConfig)
{
    auto parseFormat = static_cast<ParserFormat>((int8_t)jParseFormat);
    std::string exprs[jExprsLength];
    GetExpressions(env, jExprs, exprs, jExprsLength);

    auto inputTypesCharPtr = env->GetStringUTFChars(jInputTypes, JNI_FALSE);
    auto inputDataTypes = Deserialize(inputTypesCharPtr);
    env->ReleaseStringUTFChars(jInputTypes, inputTypesCharPtr);

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    auto overflowConfig = operatorConfig.GetOverflowConfig();
    std::unordered_map<std::string, std::string> configs = {};
    configs[config::QueryConfig::KIsOverFlowASNull] = overflowConfig->IsOverflowAsNull() ? "true" : "false";
    config::QueryConfig queryConfig(configs);
    bool isSkipVerify = operatorConfig.IsSkipVerify();
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    std::vector<omniruntime::expressions::Expr *> expressions;
    JNI_METHOD_START
    if (parseFormat == JSON) {
        nlohmann::json jsonExprs[jExprsLength];
        for (int32_t i = 0; i < jExprsLength; i++) {
            jsonExprs[i] = nlohmann::json::parse(exprs[i]);
        }
        expressions = JSONParser::ParseJSON(jsonExprs, jExprsLength);
    } else {
        Parser parser;
        expressions = parser.ParseExpressions(exprs, jExprsLength, inputDataTypes);
    }
    JNI_METHOD_END(0L)
    if (expressions.size() != static_cast<size_t>(jExprsLength)) {
        Expr::DeleteExprs(expressions);
        return 0;
    }

    if (!CheckExpressionsSupported(isSkipVerify, expressions)) {
        Expr::DeleteExprs(expressions);
        return 0;
    }

    ProjectionOperatorFactory *factory = nullptr;
    auto exprEvaluator = std::make_shared<ExpressionEvaluator>(expressions, inputDataTypes, queryConfig);
    if (!exprEvaluator->IsSupportedExpr()) {
        return 0;
    }

    factory = new ProjectionOperatorFactory(std::move(exprEvaluator));
    return reinterpret_cast<intptr_t>(static_cast<void *>(factory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_join_OmniHashBuilderOperatorFactory_createHashBuilderOperatorFactory(JNIEnv *env,
    jclass jObj, jint jJoinType, jstring jBuildTypes, jintArray jBuildHashCols, jint jOperatorCount,
    jstring jOperatorConfig)
{
    auto buildTypesCharPtr = env->GetStringUTFChars(jBuildTypes, JNI_FALSE);
    auto buildHashColsCount = env->GetArrayLength(jBuildHashCols);
    auto buildHashColsArr = env->GetIntArrayElements(jBuildHashCols, JNI_FALSE);

    auto buildDataTypes = Deserialize(buildTypesCharPtr);
    env->ReleaseStringUTFChars(jBuildTypes, buildTypesCharPtr);

    HashBuilderOperatorFactory *hashBuilderOperatorFactory = nullptr;
    JNI_METHOD_START
    hashBuilderOperatorFactory = HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory((JoinType)jJoinType,
        buildDataTypes, buildHashColsArr, buildHashColsCount, jOperatorCount);
    JNI_METHOD_END(0L)

    env->ReleaseIntArrayElements(jBuildHashCols, buildHashColsArr, 0);
    return reinterpret_cast<intptr_t>(static_cast<void *>(hashBuilderOperatorFactory));
}

omniruntime::expressions::Expr *CreateJoinFilterExpr(const std::string &filterString)
{
    omniruntime::expressions::Expr *filterExpr = nullptr;
    if (!filterString.empty()) {
        filterExpr = JSONParser::ParseJSON(nlohmann::json::parse(filterString));
        if (filterExpr == nullptr) {
            throw omniruntime::exception::OmniException("EXPRESSION_NOT_SUPPORT",
                "The expression is not supported yet.");
        }
    }
    return filterExpr;
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_join_OmniLookupJoinOperatorFactory_createLookupJoinOperatorFactory(JNIEnv *env,
    jclass jObj, jstring jProbeTypes, jintArray jProbeOutputCols, jintArray jProbeHashCols, jintArray jBuildOutputCols,
    jstring jBuildOutputTypes, jlong jHashBuilderOperatorFactory, jstring jFilter,
    jboolean isShuffleExchangeBuildPlan, jstring jOperatorConfig)
{
    auto probeTypesCharPtr = env->GetStringUTFChars(jProbeTypes, JNI_FALSE);
    auto probeOutputColsArr = env->GetIntArrayElements(jProbeOutputCols, JNI_FALSE);
    auto probeHashColsCount = env->GetArrayLength(jProbeHashCols);
    auto probeHashColsArr = env->GetIntArrayElements(jProbeHashCols, JNI_FALSE);
    auto buildOutputColsArr = env->GetIntArrayElements(jBuildOutputCols, JNI_FALSE);
    auto buildOutputColsCount = env->GetArrayLength(jBuildOutputCols);
    auto buildOutputTypesCharPtr = env->GetStringUTFChars(jBuildOutputTypes, JNI_FALSE);
    auto probeOutputColsCount = env->GetArrayLength(jProbeOutputCols);

    auto probeDataTypes = Deserialize(probeTypesCharPtr);
    auto buildOutputDataTypes = Deserialize(buildOutputTypesCharPtr);
    env->ReleaseStringUTFChars(jProbeTypes, probeTypesCharPtr);
    env->ReleaseStringUTFChars(jBuildOutputTypes, buildOutputTypesCharPtr);

    auto filterChars = env->GetStringUTFChars(jFilter, JNI_FALSE);
    std::string filterExpression = std::string(filterChars);
    env->ReleaseStringUTFChars(jFilter, filterChars);
    Expr *filterExpr = nullptr;
    JNI_METHOD_START
    // extract the expression and the BuildDataTypes to parse the expression
    filterExpr = CreateJoinFilterExpr(filterExpression);
    JNI_METHOD_END(0L)

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    auto overflowConfig = operatorConfig.GetOverflowConfig();
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    LookupJoinOperatorFactory *lookupJoinOperatorFactory = nullptr;
    JNI_METHOD_START
    lookupJoinOperatorFactory = LookupJoinOperatorFactory::CreateLookupJoinOperatorFactory(probeDataTypes,
        probeOutputColsArr, probeOutputColsCount, probeHashColsArr, probeHashColsCount, buildOutputColsArr,
        buildOutputColsCount, buildOutputDataTypes, jHashBuilderOperatorFactory, filterExpr,
        isShuffleExchangeBuildPlan, overflowConfig);
    JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, { filterExpr })
    Expr::DeleteExprs({ filterExpr });

    env->ReleaseIntArrayElements(jProbeOutputCols, probeOutputColsArr, 0);
    env->ReleaseIntArrayElements(jProbeHashCols, probeHashColsArr, 0);
    env->ReleaseIntArrayElements(jBuildOutputCols, buildOutputColsArr, 0);
    return reinterpret_cast<intptr_t>(static_cast<void *>(lookupJoinOperatorFactory));
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_operator_union_OmniUnionOperatorFactory_createUnionOperatorFactory(
    JNIEnv *env, jobject jObj, jstring jSourceTypes, jboolean jDistinct)
{
    const char *sourceTypesCharPtr = env->GetStringUTFChars(jSourceTypes, JNI_FALSE);
    auto sourcesTypes = Deserialize(sourceTypesCharPtr);
    env->ReleaseStringUTFChars(jSourceTypes, sourceTypesCharPtr);
    int32_t sourceTypesCount = sourcesTypes.GetSize();

    UnionOperatorFactory *unionOperatorFactory = nullptr;
    JNI_METHOD_START
    unionOperatorFactory = new UnionOperatorFactory(sourcesTypes, sourceTypesCount, jDistinct);
    JNI_METHOD_END(0L)

    return reinterpret_cast<intptr_t>(static_cast<void *>(unionOperatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_sort_OmniSortWithExprOperatorFactory_createSortWithExprOperatorFactory(JNIEnv *env,
    jclass jObj, jstring jSourceTypes, jintArray jOutputCols, jobjectArray jSortKeys, jintArray jAscendings,
    jintArray jNullFirsts, jstring jOperatorConfig)
{
    JNI_METHOD_START
    auto sourceTypes = Deserialize(ReadFactoryString(env, jSourceTypes).c_str());
    auto output = ReadFactoryInts(env, jOutputCols);
    const auto keyCount = RequiredArrayLength(env, jSortKeys);
    auto ascending = ReadFactoryInts(env, jAscendings, keyCount);
    auto nullsFirst = ReadFactoryInts(env, jNullFirsts, keyCount);
    auto config = OperatorConfig::DeserializeOperatorConfig(ReadFactoryString(env, jOperatorConfig));
    FactoryExpressionList expressions;
    ReadFactoryExpressions(env, jSortKeys, expressions);
    int32_t empty = 0;
    auto *factory = SortWithExprOperatorFactory::CreateSortWithExprOperatorFactory(sourceTypes,
        output.empty() ? &empty : output.data(), output.size(), expressions.keys,
        ascending.empty() ? &empty : ascending.data(), nullsFirst.empty() ? &empty : nullsFirst.data(),
        keyCount, config);
    return reinterpret_cast<jlong>(factory);
    JNI_METHOD_END(0L)
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_join_OmniHashBuilderWithExprOperatorFactory_createHashBuilderWithExprOperatorFactory(
    JNIEnv *env, jclass jObj, jint jJoinType, jint jBuildSide, jstring jBuildTypes, jobjectArray jBuildHashKeys,
    jint jHashTableCount, jstring jOperatorConfig)
{
    auto buildTypesChars = env->GetStringUTFChars(jBuildTypes, JNI_FALSE);
    auto buildHashKeysCount = env->GetArrayLength(jBuildHashKeys);
    std::string buildHashKeysArr[buildHashKeysCount];
    GetExpressions(env, jBuildHashKeys, buildHashKeysArr, buildHashKeysCount);
    auto buildDataTypes = Deserialize(buildTypesChars);
    env->ReleaseStringUTFChars(jBuildTypes, buildTypesChars);

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    auto overflowConfig = operatorConfig.GetOverflowConfig();
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    std::vector<omniruntime::expressions::Expr *> buildHashKeysArrExprs;
    JNI_METHOD_START
    // parse the expressions
    GetExprsFromJson(buildHashKeysArr, buildHashKeysCount, buildHashKeysArrExprs);
    JNI_METHOD_END(0L)

    HashBuilderWithExprOperatorFactory *operatorFactory = nullptr;
    JNI_METHOD_START
    operatorFactory = HashBuilderWithExprOperatorFactory::CreateHashBuilderWithExprOperatorFactory((JoinType)jJoinType,
        (BuildSide)jBuildSide, buildDataTypes, buildHashKeysArrExprs, jHashTableCount, overflowConfig);
    JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, buildHashKeysArrExprs)
    Expr::DeleteExprs(buildHashKeysArrExprs);

    return reinterpret_cast<intptr_t>(static_cast<void *>(operatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_join_OmniLookupJoinWithExprOperatorFactory_createLookupJoinWithExprOperatorFactory(
    JNIEnv *env, jclass jObj, jstring jProbeTypes, jintArray jProbeOutputCols, jobjectArray jProbeHashKeys,
    jintArray jBuildOutputCols, jstring jBuildOutputTypes, jlong jHashBuilderOperatorFactory,
    jstring jFilter, jboolean isShuffleExchangeBuildPlan, jstring jOperatorConfig)
{
    auto probeTypesChars = env->GetStringUTFChars(jProbeTypes, JNI_FALSE);
    auto probeOutputCols = env->GetIntArrayElements(jProbeOutputCols, JNI_FALSE);
    auto probeHashKeysCount = env->GetArrayLength(jProbeHashKeys);
    std::string probeHashKeysArr[probeHashKeysCount];
    GetExpressions(env, jProbeHashKeys, probeHashKeysArr, probeHashKeysCount);
    auto buildOutputCols = env->GetIntArrayElements(jBuildOutputCols, JNI_FALSE);
    auto buildOutputColsCount = env->GetArrayLength(jBuildOutputCols);
    auto buildOutputTypesChars = env->GetStringUTFChars(jBuildOutputTypes, JNI_FALSE);
    jint probeOutputColsCount = env->GetArrayLength(jProbeOutputCols);

    auto probeDataTypes = Deserialize(probeTypesChars);
    auto buildOutputDataTypes = Deserialize(buildOutputTypesChars);
    env->ReleaseStringUTFChars(jProbeTypes, probeTypesChars);
    env->ReleaseStringUTFChars(jBuildOutputTypes, buildOutputTypesChars);

    auto filterChars = env->GetStringUTFChars(jFilter, JNI_FALSE);
    std::string filterExpression = std::string(filterChars);
    env->ReleaseStringUTFChars(jFilter, filterChars);
    Expr *filterExpr = nullptr;
    JNI_METHOD_START
    // extract the expression and the BuildDataTypes to parse the expression
    filterExpr = CreateJoinFilterExpr(filterExpression);
    JNI_METHOD_END(0L)

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    auto overflowConfig = operatorConfig.GetOverflowConfig();
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    std::vector<omniruntime::expressions::Expr *> probeHashKeysArrExprs;
    JNI_METHOD_START
    // parse the expressions
    GetExprsFromJson(probeHashKeysArr, probeHashKeysCount, probeHashKeysArrExprs);
    JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, { filterExpr })

    LookupJoinWithExprOperatorFactory *operatorFactory = nullptr;
    JNI_METHOD_START
    operatorFactory = LookupJoinWithExprOperatorFactory::CreateLookupJoinWithExprOperatorFactory(probeDataTypes,
        probeOutputCols, probeOutputColsCount, probeHashKeysArrExprs, probeHashKeysCount, buildOutputCols,
        buildOutputColsCount, buildOutputDataTypes, jHashBuilderOperatorFactory, filterExpr,
        isShuffleExchangeBuildPlan, overflowConfig);
    JNI_METHOD_END_WITH_MULTI_EXPRS(0L, { filterExpr }, probeHashKeysArrExprs)
    Expr::DeleteExprs({ filterExpr });
    Expr::DeleteExprs(probeHashKeysArrExprs);

    env->ReleaseIntArrayElements(jProbeOutputCols, probeOutputCols, 0);
    env->ReleaseIntArrayElements(jBuildOutputCols, buildOutputCols, 0);
    return reinterpret_cast<intptr_t>(static_cast<void *>(operatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_join_OmniLookupOuterJoinWithExprOperatorFactory_createLookupOuterJoinWithExprOperatorFactory(
    JNIEnv *env, jclass jObj, jstring jProbeTypes, jintArray jProbeOutputCols, jobjectArray jProbeHashKeys,
    jintArray jBuildOutputCols, jstring jBuildOutputTypes, jlong jHashBuilderOperatorFactory)
{
    auto probeTypesChars = env->GetStringUTFChars(jProbeTypes, JNI_FALSE);
    auto probeOutputCols = env->GetIntArrayElements(jProbeOutputCols, JNI_FALSE);
    auto probeHashKeysCount = env->GetArrayLength(jProbeHashKeys);
    std::string probeHashKeysArr[probeHashKeysCount];
    GetExpressions(env, jProbeHashKeys, probeHashKeysArr, probeHashKeysCount);
    auto buildOutputCols = env->GetIntArrayElements(jBuildOutputCols, JNI_FALSE);
    auto buildOutputTypesChars = env->GetStringUTFChars(jBuildOutputTypes, JNI_FALSE);
    jint probeOutputColsCount = env->GetArrayLength(jProbeOutputCols);

    auto probeDataTypes = Deserialize(probeTypesChars);
    auto buildOutputDataTypes = Deserialize(buildOutputTypesChars);
    env->ReleaseStringUTFChars(jProbeTypes, probeTypesChars);
    env->ReleaseStringUTFChars(jBuildOutputTypes, buildOutputTypesChars);

    std::vector<omniruntime::expressions::Expr *> probeHashKeysArrExprs;
    JNI_METHOD_START
    // parse the expressions
    GetExprsFromJson(probeHashKeysArr, probeHashKeysCount, probeHashKeysArrExprs);
    JNI_METHOD_END(0L)

    LookupOuterJoinWithExprOperatorFactory *operatorFactory = nullptr;
    JNI_METHOD_START
    operatorFactory = LookupOuterJoinWithExprOperatorFactory::CreateLookupOuterJoinWithExprOperatorFactory(
        probeDataTypes, probeOutputCols, probeOutputColsCount, probeHashKeysArrExprs, probeHashKeysCount,
        buildOutputCols, buildOutputDataTypes, jHashBuilderOperatorFactory);
    JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, probeHashKeysArrExprs)
    Expr::DeleteExprs(probeHashKeysArrExprs);

    env->ReleaseIntArrayElements(jProbeOutputCols, probeOutputCols, 0);
    env->ReleaseIntArrayElements(jBuildOutputCols, buildOutputCols, 0);
    return reinterpret_cast<intptr_t>(static_cast<void *>(operatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_join_OmniLookupOuterJoinOperatorFactory_createLookupOuterJoinOperatorFactory(
    JNIEnv *env, jclass jObj, jstring jProbeTypes, jintArray jProbeOutputCols, jintArray jBuildOutputCols,
    jstring jBuildOutputTypes, jlong jHashBuilderOperatorFactory)
{
    auto probeTypesChars = env->GetStringUTFChars(jProbeTypes, JNI_FALSE);
    auto probeOutputCols = env->GetIntArrayElements(jProbeOutputCols, JNI_FALSE);
    auto buildOutputCols = env->GetIntArrayElements(jBuildOutputCols, JNI_FALSE);
    auto buildOutputTypesChars = env->GetStringUTFChars(jBuildOutputTypes, JNI_FALSE);
    jint probeOutputColsCount = env->GetArrayLength(jProbeOutputCols);

    auto probeDataTypes = Deserialize(probeTypesChars);
    auto buildOutputDataTypes = Deserialize(buildOutputTypesChars);
    env->ReleaseStringUTFChars(jProbeTypes, probeTypesChars);
    env->ReleaseStringUTFChars(jBuildOutputTypes, buildOutputTypesChars);

    LookupOuterJoinOperatorFactory *operatorFactory = nullptr;
    JNI_METHOD_START
    operatorFactory = LookupOuterJoinOperatorFactory::CreateLookupOuterJoinOperatorFactory(probeDataTypes,
        probeOutputCols, probeOutputColsCount, buildOutputCols, buildOutputDataTypes, jHashBuilderOperatorFactory);
    JNI_METHOD_END(0L)

    env->ReleaseIntArrayElements(jProbeOutputCols, probeOutputCols, 0);
    env->ReleaseIntArrayElements(jBuildOutputCols, buildOutputCols, 0);
    return reinterpret_cast<intptr_t>(static_cast<void *>(operatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_window_OmniWindowWithExprOperatorFactory_createWindowWithExprOperatorFactory(
    JNIEnv *env, jobject jObj, jstring jSourceTypes, jintArray jOutputChannels, jintArray jWindowFunction,
    jintArray jPartitionChannels, jintArray JPreGroupedChannels, jintArray jSortChannels, jintArray jSortOrder,
    jintArray jSortNullFirsts, jint preSortedChannelPrefix, jint expectedPositions, jobjectArray jArgumentKeys,
    jstring jWindowFunctionReturnType, jintArray jWindowFrameTypes, jintArray jWindowFrameStartTypes,
    jintArray jWindowFrameStartChannels, jintArray jWindowFrameEndTypes, jintArray jWindowFrameEndChannels,
    jstring jOperatorConfig)
{
    auto sourceTypesCharPtr = env->GetStringUTFChars(jSourceTypes, JNI_FALSE);
    jint *outputChannels = env->GetIntArrayElements(jOutputChannels, JNI_FALSE);
    jint *windowFunction = env->GetIntArrayElements(jWindowFunction, JNI_FALSE);
    jint *partitionChannels = env->GetIntArrayElements(jPartitionChannels, JNI_FALSE);
    jint *preGroupedChannels = env->GetIntArrayElements(JPreGroupedChannels, JNI_FALSE);
    jint *sortChannels = env->GetIntArrayElements(jSortChannels, JNI_FALSE);
    jint *sortOrder = env->GetIntArrayElements(jSortOrder, JNI_FALSE);
    jint *sortNullFirsts = env->GetIntArrayElements(jSortNullFirsts, JNI_FALSE);
    jint *windowFrameTypes = env->GetIntArrayElements(jWindowFrameTypes, JNI_FALSE);
    jint *windowFrameStartTypes = env->GetIntArrayElements(jWindowFrameStartTypes, JNI_FALSE);
    jint *windowFrameStartChannels = env->GetIntArrayElements(jWindowFrameStartChannels, JNI_FALSE);
    jint *windowFrameEndTypes = env->GetIntArrayElements(jWindowFrameEndTypes, JNI_FALSE);
    jint *windowFrameEndChannels = env->GetIntArrayElements(jWindowFrameEndChannels, JNI_FALSE);

    auto argumentKeysArrCount = env->GetArrayLength(jArgumentKeys);
    std::string argumentKeysArr[argumentKeysArrCount];
    GetExpressions(env, jArgumentKeys, argumentKeysArr, argumentKeysArrCount);
    auto windowFunctionReturnTypeCharPtr = env->GetStringUTFChars(jWindowFunctionReturnType, JNI_FALSE);

    auto inputDataTypes = Deserialize(sourceTypesCharPtr);
    auto outputDataTypes = Deserialize(windowFunctionReturnTypeCharPtr);
    env->ReleaseStringUTFChars(jSourceTypes, sourceTypesCharPtr);
    env->ReleaseStringUTFChars(jWindowFunctionReturnType, windowFunctionReturnTypeCharPtr);

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    jint outputColsCount = env->GetArrayLength(jOutputChannels);
    jint windowFunctionCount = env->GetArrayLength(jWindowFunction);
    jint partitionCount = env->GetArrayLength(jPartitionChannels);
    jint preGroupedCount = env->GetArrayLength(JPreGroupedChannels);
    jint sortColCount = env->GetArrayLength(jSortChannels);
    jint argumentKeysCount = env->GetArrayLength(jArgumentKeys);

    std::vector<omniruntime::expressions::Expr *> argumentKeysArrExprs;
    JNI_METHOD_START
    // parse the expressions
    GetExprsFromJson(argumentKeysArr, argumentKeysCount, argumentKeysArrExprs);
    JNI_METHOD_END(0L)

    WindowWithExprOperatorFactory *windowWithExprOperatorFactory = nullptr;
    JNI_METHOD_START
    windowWithExprOperatorFactory =
        WindowWithExprOperatorFactory::CreateWindowWithExprOperatorFactory(inputDataTypes, outputChannels,
        outputColsCount, windowFunction, windowFunctionCount, partitionChannels, partitionCount, preGroupedChannels,
        preGroupedCount, sortChannels, sortOrder, sortNullFirsts, sortColCount, preSortedChannelPrefix,
        expectedPositions, outputDataTypes, argumentKeysArrExprs, argumentKeysCount, windowFrameTypes,
        windowFrameStartTypes, windowFrameStartChannels, windowFrameEndTypes, windowFrameEndChannels, operatorConfig);
    JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, argumentKeysArrExprs)
    Expr::DeleteExprs(argumentKeysArrExprs);

    env->ReleaseIntArrayElements(jOutputChannels, outputChannels, 0);
    env->ReleaseIntArrayElements(jWindowFunction, windowFunction, 0);
    env->ReleaseIntArrayElements(jPartitionChannels, partitionChannels, 0);
    env->ReleaseIntArrayElements(JPreGroupedChannels, preGroupedChannels, 0);
    env->ReleaseIntArrayElements(jSortChannels, sortChannels, 0);
    env->ReleaseIntArrayElements(jSortOrder, sortOrder, 0);
    env->ReleaseIntArrayElements(jSortNullFirsts, sortNullFirsts, 0);
    env->ReleaseIntArrayElements(jWindowFrameTypes, windowFrameTypes, 0);
    env->ReleaseIntArrayElements(jWindowFrameStartTypes, windowFrameStartTypes, 0);
    env->ReleaseIntArrayElements(jWindowFrameStartChannels, windowFrameStartChannels, 0);
    env->ReleaseIntArrayElements(jWindowFrameEndTypes, windowFrameEndTypes, 0);
    env->ReleaseIntArrayElements(jWindowFrameEndChannels, windowFrameEndChannels, 0);
    return reinterpret_cast<intptr_t>(static_cast<void *>(windowWithExprOperatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_aggregator_OmniHashAggregationWithExprOperatorFactory_createHashAggregationWithExprOperatorFactory(
    JNIEnv *env, jclass jObj, jobjectArray jGroupByChannel, jobjectArray jAggChannels, jobjectArray jAggChannelsFilter,
    jstring jSourceType, jintArray jAggFuncType, jintArray jMaskCols, jobjectArray jOutputType,
    jbooleanArray jInputRaws, jbooleanArray jOutputPartials, jstring jOperatorConfig)
{
    JNI_METHOD_START
    AggregationFactoryArguments args(env, jGroupByChannel, jAggChannels, jAggChannelsFilter, jSourceType,
        jAggFuncType, jMaskCols, jOutputType, jInputRaws, jOutputPartials, jOperatorConfig);
    auto &expressions = args.expressions;
    auto *factory = new HashAggregationWithExprOperatorFactory(expressions.groups.keys, expressions.groups.keys.size(),
        expressions.inputs, expressions.filters, args.sourceTypes, args.outputTypes, args.functions, args.maskColumns,
        args.inputRaws, args.outputPartials, args.config);
    return reinterpret_cast<jlong>(factory);
    JNI_METHOD_END(0L)
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_aggregator_OmniAggregationWithExprOperatorFactory_createAggregationWithExprOperatorFactory(
    JNIEnv *env, jclass jObj, jobjectArray jGroupByChannel, jobjectArray jAggChannels, jobjectArray jAggChannelsFilter,
    jstring jSourceType, jintArray jAggFuncType, jintArray jMaskCols, jobjectArray jOutputType,
    jbooleanArray jInputRaws, jbooleanArray jOutputPartials, jstring jOperatorConfig)
{
    JNI_METHOD_START
    AggregationFactoryArguments args(env, jGroupByChannel, jAggChannels, jAggChannelsFilter, jSourceType,
        jAggFuncType, jMaskCols, jOutputType, jInputRaws, jOutputPartials, jOperatorConfig);
    auto &expressions = args.expressions;
    auto *factory = new AggregationWithExprOperatorFactory(expressions.groups.keys, expressions.groups.keys.size(),
        expressions.inputs, args.sourceTypes, args.outputTypes, args.functions, expressions.filters, args.maskColumns,
        args.inputRaws, args.outputPartials, args.config.GetOverflowConfig(), args.config.IsStatisticalAggregate());
    return reinterpret_cast<jlong>(factory);
    JNI_METHOD_END(0L)
}


JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_topn_OmniTopNWithExprOperatorFactory_createTopNWithExprOperatorFactory(JNIEnv *env,
    jclass jObj, jstring jSourceTypes, jint jN, jint jOffset, jobjectArray jSortKeys, jintArray jSortAsc,
    jintArray jSortNullFirsts, jstring jOperatorConfig)
{
    JNI_METHOD_START
    auto sourceTypes = Deserialize(ReadFactoryString(env, jSourceTypes).c_str());
    const auto keyCount = RequiredArrayLength(env, jSortKeys);
    auto ascending = ReadFactoryInts(env, jSortAsc, keyCount);
    auto nullsFirst = ReadFactoryInts(env, jSortNullFirsts, keyCount);
    auto config = OperatorConfig::DeserializeOperatorConfig(ReadFactoryString(env, jOperatorConfig));
    FactoryExpressionList expressions;
    ReadFactoryExpressions(env, jSortKeys, expressions);
    int32_t empty = 0;
    auto *factory = new TopNWithExprOperatorFactory(sourceTypes, jN, jOffset, expressions.keys,
        ascending.empty() ? &empty : ascending.data(), nullsFirst.empty() ? &empty : nullsFirst.data(),
        keyCount, config.GetOverflowConfig());
    return reinterpret_cast<jlong>(factory);
    JNI_METHOD_END(0L)
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_operator_OmniOperatorFactory_closeNativeOperatorFactory(JNIEnv *env,
    jclass jclz, jlong jNativeOperatorFactory)
{
    auto nativeOperatorFactory = reinterpret_cast<OperatorFactory *>(jNativeOperatorFactory);
    delete nativeOperatorFactory;
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_operator_limit_OmniLimitOperatorFactory_createLimitOperatorFactory(
    JNIEnv *env, jclass jObj, jint jLimit, jint jOffset)
{
    LimitOperatorFactory *limitOperatorFactory = nullptr;
    JNI_METHOD_START
    limitOperatorFactory = LimitOperatorFactory::CreateLimitOperatorFactory(jLimit, jOffset);
    JNI_METHOD_END(0L)
    return reinterpret_cast<intptr_t>(static_cast<void *>(limitOperatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_limit_OmniDistinctLimitOperatorFactory_createDistinctLimitOperatorFactory(
    JNIEnv *env, jclass jObj, jstring jSoureTypes, jintArray jDistinctChannel, jint jHashChannel, jlong jLimit)
{
    auto distinctColCount = (int32_t)env->GetArrayLength(jDistinctChannel);
    jint *distinctCols = env->GetIntArrayElements(jDistinctChannel, JNI_FALSE);

    const char *sourceTypesCharPtr = env->GetStringUTFChars(jSoureTypes, JNI_FALSE);
    auto sourceTypes = Deserialize(sourceTypesCharPtr);
    env->ReleaseStringUTFChars(jSoureTypes, sourceTypesCharPtr);

    DistinctLimitOperatorFactory *distinctLimitOperatorFactory = nullptr;
    JNI_METHOD_START
    distinctLimitOperatorFactory = DistinctLimitOperatorFactory::CreateDistinctLimitOperatorFactory(sourceTypes,
        distinctCols, distinctColCount, jHashChannel, jLimit);
    JNI_METHOD_END(0L)
    env->ReleaseIntArrayElements(jDistinctChannel, distinctCols, 0);
    return reinterpret_cast<intptr_t>(static_cast<void *>(distinctLimitOperatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_join_OmniSmjStreamedTableWithExprOperatorFactory_createSmjStreamedTableWithExprOperatorFactory(
    JNIEnv *env, jclass jObj, jstring jSourceTypes, jobjectArray jEqualKeyExprs, jintArray jOutputChannels,
    jint jJoinType, jstring jFilter, jstring jOperatorConfig)
{
    switch ((JoinType)jJoinType) {
        case JoinType::OMNI_JOIN_TYPE_INNER:
        case JoinType::OMNI_JOIN_TYPE_LEFT:
        case JoinType::OMNI_JOIN_TYPE_FULL:
        case JoinType::OMNI_JOIN_TYPE_LEFT_SEMI:
        case JoinType::OMNI_JOIN_TYPE_LEFT_ANTI:
            break;
        default:
            return 0L;
    }

    auto streamedTypesChars = env->GetStringUTFChars(jSourceTypes, JNI_FALSE);
    auto streamedDataTypes = Deserialize(streamedTypesChars);
    env->ReleaseStringUTFChars(jSourceTypes, streamedTypesChars);

    auto streamedKeyExpsCount = env->GetArrayLength(jEqualKeyExprs);
    std::string streamedKeyExpsArr[streamedKeyExpsCount];
    GetExpressions(env, jEqualKeyExprs, streamedKeyExpsArr, streamedKeyExpsCount);

    auto streamedOutputColsCnt = env->GetArrayLength(jOutputChannels);
    auto streamedOutputCols = env->GetIntArrayElements(jOutputChannels, JNI_FALSE);

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    auto overflowConfig = operatorConfig.GetOverflowConfig();
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    std::string filterExpression;
    if (jFilter == nullptr) {
        filterExpression = "";
    } else {
        auto filterChars = env->GetStringUTFChars(jFilter, JNI_FALSE);
        filterExpression = std::string(filterChars);
        env->ReleaseStringUTFChars(jFilter, filterChars);
    }

    std::vector<omniruntime::expressions::Expr *> streamedKeysArrExprs;
    JNI_METHOD_START
    // parse the expressions
    GetExprsFromJson(streamedKeyExpsArr, streamedKeyExpsCount, streamedKeysArrExprs);
    JNI_METHOD_END(0L)

    StreamedTableWithExprOperatorFactory *operatorFactory = nullptr;
    JNI_METHOD_START
    operatorFactory = StreamedTableWithExprOperatorFactory::CreateStreamedTableWithExprOperatorFactory(
        streamedDataTypes, streamedKeysArrExprs, streamedKeyExpsCount, streamedOutputCols, streamedOutputColsCnt,
        (JoinType)jJoinType, filterExpression, overflowConfig);
    JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, streamedKeysArrExprs)
    Expr::DeleteExprs(streamedKeysArrExprs);

    env->ReleaseIntArrayElements(jOutputChannels, streamedOutputCols, 0);
    return reinterpret_cast<intptr_t>(static_cast<void *>(operatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_join_OmniSmjBufferedTableWithExprOperatorFactory_createSmjBufferedTableWithExprOperatorFactory(
    JNIEnv *env, jclass jObj, jstring jSourceTypes, jobjectArray jEqualKeyExprs, jintArray jOutputChannels,
    jlong jSmjStreamedTableWithExprOperatorFactory, jstring jOperatorConfig)
{
    auto bufferedTypesChars = env->GetStringUTFChars(jSourceTypes, JNI_FALSE);
    auto bufferedDataTypes = Deserialize(bufferedTypesChars);
    env->ReleaseStringUTFChars(jSourceTypes, bufferedTypesChars);

    auto bufferedKeyExpsCnt = env->GetArrayLength(jEqualKeyExprs);
    std::string bufferedKeyExpsArr[bufferedKeyExpsCnt];
    GetExpressions(env, jEqualKeyExprs, bufferedKeyExpsArr, bufferedKeyExpsCnt);

    auto bufferedOutputCols = env->GetIntArrayElements(jOutputChannels, JNI_FALSE);
    auto bufferedOutputColsCnt = env->GetArrayLength(jOutputChannels);

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    auto overflowConfig = operatorConfig.GetOverflowConfig();
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    std::vector<omniruntime::expressions::Expr *> bufferedKeysArrExprs;
    JNI_METHOD_START
    // parse the expressions
    GetExprsFromJson(bufferedKeyExpsArr, bufferedKeyExpsCnt, bufferedKeysArrExprs);
    JNI_METHOD_END(0L)

    BufferedTableWithExprOperatorFactory *operatorFactory = nullptr;
    JNI_METHOD_START
    operatorFactory = BufferedTableWithExprOperatorFactory::CreateBufferedTableWithExprOperatorFactory(
        bufferedDataTypes, bufferedKeysArrExprs, bufferedKeyExpsCnt, bufferedOutputCols, bufferedOutputColsCnt,
        jSmjStreamedTableWithExprOperatorFactory, overflowConfig);
    JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, bufferedKeysArrExprs)
    Expr::DeleteExprs(bufferedKeysArrExprs);

    env->ReleaseIntArrayElements(jOutputChannels, bufferedOutputCols, 0);
    return reinterpret_cast<intptr_t>(static_cast<void *>(operatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_join_OmniSmjStreamedTableWithExprOperatorFactoryV3_createSmjStreamedTableWithExprOperatorFactoryV3(
    JNIEnv *env, jclass jObj, jstring jSourceTypes, jobjectArray jEqualKeyExprs, jintArray jOutputChannels,
    jint jJoinType, jstring jFilter, jstring jOperatorConfig)
{
    switch ((JoinType)jJoinType) {
        case JoinType::OMNI_JOIN_TYPE_INNER:
        case JoinType::OMNI_JOIN_TYPE_LEFT:
        case JoinType::OMNI_JOIN_TYPE_FULL:
        case JoinType::OMNI_JOIN_TYPE_LEFT_SEMI:
        case JoinType::OMNI_JOIN_TYPE_LEFT_ANTI:
            break;
        default:
            return 0L;
    }

    auto streamedTypesChars = env->GetStringUTFChars(jSourceTypes, JNI_FALSE);
    auto streamedDataTypes = Deserialize(streamedTypesChars);
    env->ReleaseStringUTFChars(jSourceTypes, streamedTypesChars);

    auto streamedKeyExpsCount = env->GetArrayLength(jEqualKeyExprs);
    std::string streamedKeyExpsArr[streamedKeyExpsCount];
    GetExpressions(env, jEqualKeyExprs, streamedKeyExpsArr, streamedKeyExpsCount);

    auto streamedOutputColsCnt = env->GetArrayLength(jOutputChannels);
    auto streamedOutputColsPtr = env->GetIntArrayElements(jOutputChannels, JNI_FALSE);
    std::vector<int32_t> streamedOutputCols(streamedOutputColsPtr, streamedOutputColsPtr + streamedOutputColsCnt);
    env->ReleaseIntArrayElements(jOutputChannels, streamedOutputColsPtr, 0);

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    std::string filterExpression;
    if (jFilter == nullptr) {
        filterExpression = "";
    } else {
        auto filterChars = env->GetStringUTFChars(jFilter, JNI_FALSE);
        filterExpression = std::string(filterChars);
        env->ReleaseStringUTFChars(jFilter, filterChars);
    }

    std::vector<omniruntime::expressions::Expr *> streamedKeysArrExprs;
    JNI_METHOD_START
    // parse the expressions
    GetExprsFromJson(streamedKeyExpsArr, streamedKeyExpsCount, streamedKeysArrExprs);
    JNI_METHOD_END(0L)

    StreamedTableWithExprOperatorFactoryV3 *operatorFactory = nullptr;
    JNI_METHOD_START
    operatorFactory =
        StreamedTableWithExprOperatorFactoryV3::CreateStreamedTableWithExprOperatorFactory(streamedDataTypes,
        streamedKeysArrExprs, streamedOutputCols, (JoinType)jJoinType, filterExpression, operatorConfig);
    JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, streamedKeysArrExprs)
    Expr::DeleteExprs(streamedKeysArrExprs);

    return reinterpret_cast<intptr_t>(static_cast<void *>(operatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_join_OmniSmjBufferedTableWithExprOperatorFactoryV3_createSmjBufferedTableWithExprOperatorFactoryV3(
    JNIEnv *env, jclass jObj, jstring jSourceTypes, jobjectArray jEqualKeyExprs, jintArray jOutputChannels,
    jlong jSmjStreamedTableWithExprOperatorFactory, jstring jOperatorConfig)
{
    auto bufferedTypesChars = env->GetStringUTFChars(jSourceTypes, JNI_FALSE);
    auto bufferedDataTypes = Deserialize(bufferedTypesChars);
    env->ReleaseStringUTFChars(jSourceTypes, bufferedTypesChars);

    auto bufferedKeyExpsCnt = env->GetArrayLength(jEqualKeyExprs);
    std::string bufferedKeyExpsArr[bufferedKeyExpsCnt];
    GetExpressions(env, jEqualKeyExprs, bufferedKeyExpsArr, bufferedKeyExpsCnt);

    auto bufferedOutputColsPtr = env->GetIntArrayElements(jOutputChannels, JNI_FALSE);
    auto bufferedOutputColsCnt = env->GetArrayLength(jOutputChannels);
    std::vector<int32_t> bufferedOutputCols(bufferedOutputColsPtr, bufferedOutputColsPtr + bufferedOutputColsCnt);
    env->ReleaseIntArrayElements(jOutputChannels, bufferedOutputColsPtr, 0);

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    std::vector<omniruntime::expressions::Expr *> bufferedKeysArrExprs;
    JNI_METHOD_START
    // parse the expressions
    GetExprsFromJson(bufferedKeyExpsArr, bufferedKeyExpsCnt, bufferedKeysArrExprs);
    JNI_METHOD_END(0L)

    BufferedTableWithExprOperatorFactoryV3 *operatorFactory = nullptr;
    JNI_METHOD_START
    operatorFactory = BufferedTableWithExprOperatorFactoryV3::CreateBufferedTableWithExprOperatorFactory(
        bufferedDataTypes, bufferedKeysArrExprs, bufferedOutputCols,
        (StreamedTableWithExprOperatorFactoryV3 *)jSmjStreamedTableWithExprOperatorFactory, operatorConfig);
    JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, bufferedKeysArrExprs)
    Expr::DeleteExprs(bufferedKeysArrExprs);

    return reinterpret_cast<intptr_t>(static_cast<void *>(operatorFactory));
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_operator_OmniExprVerify_exprVerify(JNIEnv *env, jclass jObj,
    jstring jInputTypes, jint jInputLength, jstring jExpression, jobjectArray jProjections, jint jProjectLength,
    jint jParseFormat)
{
    omniruntime::expressions::Expr *filterExpr = nullptr;
    std::vector<omniruntime::expressions::Expr *> projectExprs;
    JNI_METHOD_START
    auto expressionCharPtr = env->GetStringUTFChars(jExpression, JNI_FALSE);
    std::string filterExpression = std::string(expressionCharPtr);
    auto inputTypesCharPtr = env->GetStringUTFChars(jInputTypes, JNI_FALSE);
    auto inputDataTypes = Deserialize(inputTypesCharPtr);
    env->ReleaseStringUTFChars(jInputTypes, inputTypesCharPtr);
    env->ReleaseStringUTFChars(jExpression, expressionCharPtr);
    auto inputLength = (int32_t)jInputLength;

    auto parseFormat = static_cast<ParserFormat>((int8_t)jParseFormat);
    std::string projectExpressions[jProjectLength];
    GetExpressions(env, jProjections, projectExpressions, jProjectLength);

    if (parseFormat == JSON) {
        if (!filterExpression.empty()) {
            auto filterJsonExpr = nlohmann::json::parse(filterExpression);
            filterExpr = JSONParser::ParseJSON(filterJsonExpr);
            if (filterExpr == nullptr) {
                LogWarn("The filter expression is not supported: %s", filterJsonExpr.dump(1).c_str());
                return 0;
            }
        }
        nlohmann::json jsonProjectExprs[jProjectLength];
        for (int32_t i = 0; i < jProjectLength; i++) {
            jsonProjectExprs[i] = nlohmann::json::parse(projectExpressions[i]);
        }
        projectExprs = JSONParser::ParseJSON(jsonProjectExprs, jProjectLength);
    } else {
        Parser parser;
        if (!filterExpression.empty()) {
            filterExpr = parser.ParseRowExpression(filterExpression, inputDataTypes, inputLength);
        }
        projectExprs = parser.ParseExpressions(projectExpressions, jProjectLength, inputDataTypes);
    }

    if ((!filterExpression.empty() && filterExpr == nullptr) ||
        (static_cast<size_t>(jProjectLength) != projectExprs.size())) {
        delete filterExpr;
        Expr::DeleteExprs(projectExprs);
        return 0;
    }

    if (filterExpr != nullptr && !CheckExpressionSupported(false, filterExpr)) {
        delete filterExpr;
        Expr::DeleteExprs(projectExprs);
        return 0;
    }
    if (!CheckExpressionsSupported(false, projectExprs)) {
        delete filterExpr;
        Expr::DeleteExprs(projectExprs);
        return 0;
    }
    JNI_METHOD_END_WITH_MULTI_EXPRS(0, { filterExpr }, projectExprs)
    Expr::DeleteExprs({ filterExpr });
    Expr::DeleteExprs(projectExprs);
    return 1;
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_filter_OmniBloomFilterOperatorFactory_createBloomFilterOperatorFactory(JNIEnv *env,
    jclass jObj, jint jInputVersion)
{
    auto inputVersion = (int32_t)jInputVersion;

    BloomFilterOperatorFactory *factory = nullptr;
    JNI_METHOD_START
    factory = new BloomFilterOperatorFactory(inputVersion);
    JNI_METHOD_END(0L)

    return reinterpret_cast<intptr_t>(static_cast<void *>(factory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_topnsort_OmniTopNSortWithExprOperatorFactory_createTopNSortWithExprOperatorFactory(
    JNIEnv *env, jclass jObj, jstring jInputTypes, jint jLimitN, jboolean jIsStrict, jobjectArray jPartitionKeys,
    jobjectArray jSortKeys, jintArray jSortAsc, jintArray jSortNullFirsts, jstring jOperatorConfig)
{
    auto inputTypesCharPtr = env->GetStringUTFChars(jInputTypes, JNI_FALSE);
    auto inputTypes = Deserialize(inputTypesCharPtr);
    env->ReleaseStringUTFChars(jInputTypes, inputTypesCharPtr);

    jint partitionKeyCount = env->GetArrayLength(jPartitionKeys);
    std::string partitionKeysArr[partitionKeyCount];
    GetExpressions(env, jPartitionKeys, partitionKeysArr, partitionKeyCount);

    jint sortKeyCount = env->GetArrayLength(jSortKeys);
    std::string sortKeysArr[sortKeyCount];
    GetExpressions(env, jSortKeys, sortKeysArr, sortKeyCount);

    std::vector<omniruntime::expressions::Expr *> partitionKeys;
    JNI_METHOD_START
    // parse the expressions
    GetExprsFromJson(partitionKeysArr, partitionKeyCount, partitionKeys);
    JNI_METHOD_END(0L)
    std::vector<omniruntime::expressions::Expr *> sortKeys;
    JNI_METHOD_START
    // parse the expressions
    GetExprsFromJson(sortKeysArr, sortKeyCount, sortKeys);
    JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, partitionKeys)

    jint *sortAscPtr = env->GetIntArrayElements(jSortAsc, JNI_FALSE);
    jint *sortNullFirstsPtr = env->GetIntArrayElements(jSortNullFirsts, JNI_FALSE);
    std::vector<int32_t> sortAscendings(sortAscPtr, sortAscPtr + sortKeyCount);
    std::vector<int32_t> sortNullFirsts(sortNullFirstsPtr, sortNullFirstsPtr + sortKeyCount);
    env->ReleaseIntArrayElements(jSortAsc, sortAscPtr, 0);
    env->ReleaseIntArrayElements(jSortNullFirsts, sortNullFirstsPtr, 0);

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    auto overflowConfig = operatorConfig.GetOverflowConfig();
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    TopNSortWithExprOperatorFactory *operatorFactory = nullptr;
    JNI_METHOD_START
    operatorFactory = new TopNSortWithExprOperatorFactory(inputTypes, jLimitN, jIsStrict, partitionKeys, sortKeys,
        sortAscendings, sortNullFirsts, overflowConfig);
    JNI_METHOD_END_WITH_MULTI_EXPRS(0L, partitionKeys, sortKeys)

    Expr::DeleteExprs(partitionKeys);
    Expr::DeleteExprs(sortKeys);
    return reinterpret_cast<intptr_t>(static_cast<void *>(operatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_window_OmniWindowGroupLimitWithExprOperatorFactory_createWindowGroupLimitWithExprOperatorFactory(
    JNIEnv *env, jclass jObj, jstring jInputTypes, jint jN, jstring jFuncName, jobjectArray jPartitionKeys,
    jobjectArray jSortKeys, jintArray jSortAsc, jintArray jSortNullFirsts, jstring jOperatorConfig)
{
    auto inputTypesCharPtr = env->GetStringUTFChars(jInputTypes, JNI_FALSE);
    auto inputTypes = Deserialize(inputTypesCharPtr);
    env->ReleaseStringUTFChars(jInputTypes, inputTypesCharPtr);

    auto funcNameCharPtr = env->GetStringUTFChars(jFuncName, JNI_FALSE);
    std::string funcName = std::string(funcNameCharPtr);
    env->ReleaseStringUTFChars(jFuncName, funcNameCharPtr);

    jint partitionKeyCount = env->GetArrayLength(jPartitionKeys);
    std::string partitionKeysArr[partitionKeyCount];
    GetExpressions(env, jPartitionKeys, partitionKeysArr, partitionKeyCount);

    jint sortKeyCount = env->GetArrayLength(jSortKeys);
    std::string sortKeysArr[sortKeyCount];
    GetExpressions(env, jSortKeys, sortKeysArr, sortKeyCount);

    std::vector<omniruntime::expressions::Expr *> partitionKeys;
    // parse the expressions
    JNI_METHOD_START
    GetExprsFromJson(partitionKeysArr, partitionKeyCount, partitionKeys);
    JNI_METHOD_END(0L)
    std::vector<omniruntime::expressions::Expr *> sortKeys;
    JNI_METHOD_START
    GetExprsFromJson(sortKeysArr, sortKeyCount, sortKeys);
    JNI_METHOD_END_WITH_EXPRS_RELEASE(0L, partitionKeys)

    jint *sortAscPtr = env->GetIntArrayElements(jSortAsc, JNI_FALSE);
    jint *sortNullFirstsPtr = env->GetIntArrayElements(jSortNullFirsts, JNI_FALSE);
    std::vector<int32_t> sortAscendings(sortAscPtr, sortAscPtr + sortKeyCount);
    std::vector<int32_t> sortNullFirsts(sortNullFirstsPtr, sortNullFirstsPtr + sortKeyCount);
    env->ReleaseIntArrayElements(jSortAsc, sortAscPtr, 0);
    env->ReleaseIntArrayElements(jSortNullFirsts, sortNullFirstsPtr, 0);

    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    auto overflowConfig = operatorConfig.GetOverflowConfig();
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);

    WindowGroupLimitWithExprOperatorFactory *operatorFactory = nullptr;
    JNI_METHOD_START
    operatorFactory = new WindowGroupLimitWithExprOperatorFactory(inputTypes, jN, funcName, partitionKeys, sortKeys,
        sortAscendings, sortNullFirsts, overflowConfig);
    JNI_METHOD_END_WITH_MULTI_EXPRS(0L, partitionKeys, sortKeys)

    Expr::DeleteExprs(partitionKeys);
    Expr::DeleteExprs(sortKeys);
    return reinterpret_cast<intptr_t>(static_cast<void *>(operatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_join_OmniNestedLoopJoinBuildOperatorFactory_createNestedLoopJoinBuildOperatorFactory(
    JNIEnv *env, jclass jObj, jstring jBuildTypes, jintArray jBuildOutputCols)
{
    auto buildTypesCharPtr = env->GetStringUTFChars(jBuildTypes, JNI_FALSE);
    auto buildOutputColsCount = env->GetArrayLength(jBuildOutputCols);
    auto buildOutputColsArr = env->GetIntArrayElements(jBuildOutputCols, JNI_FALSE);

    auto buildDataTypes = Deserialize(buildTypesCharPtr);
    env->ReleaseStringUTFChars(jBuildTypes, buildTypesCharPtr);

    NestedLoopJoinBuildOperatorFactory *nestedLoopJoinBuildOperatorFactory = nullptr;
    JNI_METHOD_START
    nestedLoopJoinBuildOperatorFactory =
        new NestedLoopJoinBuildOperatorFactory(buildDataTypes, buildOutputColsArr, buildOutputColsCount);
    JNI_METHOD_END(0L)

    env->ReleaseIntArrayElements(jBuildOutputCols, buildOutputColsArr, 0);
    return reinterpret_cast<intptr_t>(static_cast<void *>(nestedLoopJoinBuildOperatorFactory));
}

JNIEXPORT jlong JNICALL
Java_nova_hetu_omniruntime_operator_join_OmniNestedLoopJoinLookupOperatorFactory_createNestedLoopJoinLookupOperatorFactory(
    JNIEnv *env, jclass jObj, jint jJoinType, jstring jProbeTypes, jintArray jProbeOutputCols, jstring jFilter,
    jlong jNestedLoopJoinBuildOperatorFactory, jstring jOperatorConfig)
{
    auto probeTypesCharPtr = env->GetStringUTFChars(jProbeTypes, JNI_FALSE);
    auto probeOutputColsCount = env->GetArrayLength(jProbeOutputCols);
    auto probeOutputColsArr = env->GetIntArrayElements(jProbeOutputCols, JNI_FALSE);
    auto filterChars = env->GetStringUTFChars(jFilter, JNI_FALSE);
    auto probeDataTypes = Deserialize(probeTypesCharPtr);
    std::string filterExpression = std::string(filterChars);

    env->ReleaseStringUTFChars(jProbeTypes, probeTypesCharPtr);
    env->ReleaseStringUTFChars(jFilter, filterChars);
    Expr *filterExpr = nullptr;
    JNI_METHOD_START
    // extract the expression and the BuildDataTypes to parse the expression
    filterExpr = CreateJoinFilterExpr(filterExpression);
    JNI_METHOD_END(0L)
    NestLoopJoinLookupOperatorFactory *nestLoopJoinLookupOperatorFactory = nullptr;
    JNI_METHOD_START
    auto operatorConfigChars = env->GetStringUTFChars(jOperatorConfig, JNI_FALSE);
    auto operatorConfig = OperatorConfig::DeserializeOperatorConfig(operatorConfigChars);
    auto *overflowConfig = operatorConfig.GetOverflowConfig();
    env->ReleaseStringUTFChars(jOperatorConfig, operatorConfigChars);
    auto joinType = (JoinType)jJoinType;
    nestLoopJoinLookupOperatorFactory =
        NestLoopJoinLookupOperatorFactory::CreateNestLoopJoinLookupOperatorFactory(joinType, probeDataTypes,
        probeOutputColsArr, probeOutputColsCount, filterExpr, jNestedLoopJoinBuildOperatorFactory, overflowConfig, config::QueryConfig());
    JNI_METHOD_END(0L)
    Expr::DeleteExprs({ filterExpr });
    env->ReleaseIntArrayElements(jProbeOutputCols, probeOutputColsArr, 0);
    return reinterpret_cast<intptr_t>(static_cast<void *>(nestLoopJoinLookupOperatorFactory));
}