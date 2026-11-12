#include "udf/MaeUdfRegistry.h"
#include "udf/Udf.h"

#include <initializer_list>
#include <mutex>
#include <stdexcept>

namespace mae::udf {
using namespace omniruntime::type;
using namespace omniruntime::vectorization;

const char *TypeName(DataTypeId type)
{
    switch (type) {
        case OMNI_BOOLEAN: return "boolean";
        case OMNI_INT: return "int";
        case OMNI_LONG: return "bigint";
        case OMNI_VARBINARY: return "binary";
        case OMNI_VARCHAR: return "varchar";
        default: throw std::invalid_argument("MAE UDF: unsupported scalar signature");
    }
}

std::vector<Signature> &Signatures()
{
    static std::vector<Signature> signatures = [] {
        std::vector<Signature> s;
        auto add = [&](const char *name, ScalarId id, DataTypeId output, std::vector<DataTypeId> inputs,
                       std::initializer_list<const char *> scalaNames, std::vector<const char *> inputNames = {},
                       const char *outputName = nullptr) {
            Signature value{name, id, output, std::move(inputs), std::move(inputNames), outputName};
            if (value.inputNames.empty()) {
                for (auto type : value.inputs) {
                    value.inputNames.push_back(TypeName(type));
                }
            }
            for (const auto *scalaName : scalaNames) {
                s.emplace_back(value).name = scalaName;
            }
            s.push_back(std::move(value));
        };
#define BENCH "com.huawei.mae.rdts.cbb.bench.hiveudf."
#define MODEL "com.huawei.mae.rdts.sql.modelengine.hiveudf."
#define ADD(P, N, SQL_NAME, O, ...) add(P "UDF" #N, ScalarId::N, O, {__VA_ARGS__}, {SQL_NAME})
        ADD(BENCH, CalcImeisvType, "calcImeisvType", OMNI_INT, OMNI_VARBINARY);
        ADD(MODEL, ExtractGNodeBSigUTCTime, "extractGNodeBSigUTCTime", OMNI_LONG, OMNI_LONG, OMNI_INT, OMNI_INT);
        ADD(BENCH, ExtractTacFromIMEISV, "extractTacFromIMEISV", OMNI_INT, OMNI_VARBINARY, OMNI_INT, OMNI_INT,
            OMNI_INT);
        ADD(MODEL, GenCGIStr, "genCgiStr", OMNI_VARCHAR, OMNI_LONG);
        add(MODEL "UDFGenCgi", ScalarId::GenCgi, OMNI_LONG, {OMNI_LONG, OMNI_LONG, OMNI_INT}, {"genCgi", "genCGI"});
        add(MODEL "UDFGenCgi", ScalarId::GenCgi, OMNI_LONG, {OMNI_INT, OMNI_LONG, OMNI_INT}, {});
        ADD(MODEL, GenNeId, "genNeId", OMNI_LONG, OMNI_INT);
        ADD(BENCH, GenNrCellKey, "genNrCellKey", OMNI_LONG, OMNI_INT, OMNI_INT);
        ADD(BENCH, GenNrCellKey, "genNrCellKey", OMNI_LONG, OMNI_LONG, OMNI_INT);
        ADD(BENCH, GenNrCellKey, "genNrCellKey", OMNI_LONG, OMNI_INT, OMNI_LONG);
        ADD(BENCH, GenNrCellKey, "genNrCellKey", OMNI_LONG, OMNI_LONG, OMNI_LONG);
        add(BENCH "UDFGetChangeAbnormalMrCnt", ScalarId::GetChangeAbnormalMrCnt, OMNI_INT, {OMNI_INT, OMNI_INT}, {});
        add(BENCH "UDFGetChangeMrCnt", ScalarId::GetChangeMrCnt, OMNI_INT, {OMNI_INT}, {});
        add(BENCH "UDFGetModifyAbnormalMrCnt", ScalarId::GetModifyAbnormalMrCnt, OMNI_INT,
            {OMNI_INT, OMNI_INT, OMNI_LONG, OMNI_INT, OMNI_INT, OMNI_INT}, {});
        add(BENCH "UDFGetModifyMrCnt", ScalarId::GetModifyMrCnt, OMNI_INT,
            {OMNI_INT, OMNI_LONG, OMNI_INT, OMNI_INT, OMNI_INT}, {});
        add("getChangeAbnormalMrCnt", ScalarId::ScalaGetChangeAbnormalMrCnt, OMNI_INT, {OMNI_INT, OMNI_INT}, {});
        add("getChangeMrCnt", ScalarId::ScalaGetChangeMrCnt, OMNI_INT, {OMNI_INT}, {});
        for (const auto *target : {
            "struct<TargetgNodeBID:int,TargetCellID:int,TargetPCI:int,TargetDLCarrierFreq:int>",
            "struct<TargetgNodeBID:bigint,TargetCellID:int,TargetPCI:int,TargetDLCarrierFreq:int>"}) {
            add("getModifyAbnormalMrCnt", ScalarId::ScalaGetModifyAbnormalMrCnt, OMNI_INT,
                {OMNI_INT, OMNI_INT, OMNI_ROW}, {}, {"int", "int", target});
            add("getModifyMrCnt", ScalarId::ScalaGetModifyMrCnt, OMNI_INT,
                {OMNI_INT, OMNI_ROW}, {}, {"int", target});
        }
        ADD(BENCH, ShardByLonLat, "shardByLonLat", OMNI_VARCHAR, OMNI_LONG, OMNI_LONG);
        ADD(MODEL, TranferDRsrp, "tranferDRsrp", OMNI_INT, OMNI_INT);
        ADD(MODEL, TranferDRsrq, "tranferDRsrq", OMNI_INT, OMNI_INT);
        ADD(MODEL, TranferDSinr, "tranferDSinr", OMNI_INT, OMNI_INT);
        constexpr const char *sitePosition = "struct<longitude:double,latitude:double>";
        add(MODEL "UDFExistsSameFreqCellInEllipse", ScalarId::ExistsSameFreqCellInEllipse, OMNI_BOOLEAN,
            {OMNI_ROW, OMNI_ROW}, {"existsSameFreqCellInEllipse"}, {sitePosition, sitePosition});
        constexpr const char *nbMr = "array<struct<plmnId:int,neId:bigint,cellId:int,rsrp:int,rsrq:int,carrierFreq:int>>";
        add(MODEL "UDFSortNbMrList", ScalarId::SortNbMrList, OMNI_ARRAY, {OMNI_ARRAY}, {}, {nbMr}, nbMr);
#undef ADD
#undef BENCH
#undef MODEL
        return s;
    }();
    return signatures;
}

// Use the existing simple-factory lookup slot with our nullable batch adapter.
// Both VectorFunction::Find overloads can resolve it. SimpleFunction's automatic
// NULL intersection is deliberately not used; no engine source change is needed.
class MaeAdapterFactory final : public SimpleFunctionAdapterFactory {
public:
    explicit MaeAdapterFactory(Signature signature) : signature_(std::move(signature)) {}

    std::unique_ptr<VectorFunction> createVectorFunction(const std::vector<DataTypeId> &,
        const omniruntime::config::QueryConfig &, const std::vector<omniruntime::vec::BaseVector *> &) const override
    {
        return signature_.id == ScalarId::SortNbMrList ? MakeSortNbMrList() : MakeScalarFunction(signature_);
    }

private:
    Signature signature_;
};
} // namespace mae::udf

DEFINE_GET_NUM_UDF
{
    return static_cast<int>(mae::udf::Signatures().size());
}

DEFINE_GET_UDF_ENTRIES
{
    auto &signatures = mae::udf::Signatures();
    for (size_t i = 0; i < signatures.size(); ++i) {
        auto &s = signatures[i];
        udfEntries[i] = {s.name, s.outputName ? s.outputName : mae::udf::TypeName(s.output),
            static_cast<int>(s.inputs.size()),
            s.inputNames.data(), false, false};
    }
}

DEFINE_REGISTER_UDF
{
    static std::once_flag once;
    std::call_once(once, [] {
        using namespace omniruntime::vectorization;
        for (const auto &signature : mae::udf::Signatures()) {
            const auto key = std::make_shared<omniruntime::codegen::FunctionSignature>(
                signature.name, signature.inputs, signature.output);
            VectorFunction::simpleFunctionFactoryMap_.emplace(key, [signature]() {
                return std::make_unique<mae::udf::MaeAdapterFactory>(signature);
            });
        }
    });
}
