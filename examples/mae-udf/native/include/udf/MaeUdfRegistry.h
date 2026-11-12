#pragma once

#include <string>
#include <vector>
#include <vectorization/VectorFunction.h>

namespace mae::udf {
enum class ScalarId {
    CalcImeisvType, ExtractGNodeBSigUTCTime, ExtractTacFromIMEISV, GenCGIStr,
    GenCgi, GenNeId, GenNrCellKey, GetChangeAbnormalMrCnt, GetChangeMrCnt,
    GetModifyAbnormalMrCnt, GetModifyMrCnt, ShardByLonLat, TranferDRsrp,
    TranferDRsrq, TranferDSinr, ExistsSameFreqCellInEllipse, SortNbMrList,
    ScalaGetChangeMrCnt, ScalaGetChangeAbnormalMrCnt, ScalaGetModifyMrCnt, ScalaGetModifyAbnormalMrCnt
};

struct Signature {
    const char *name;
    ScalarId id;
    omniruntime::type::DataTypeId output;
    std::vector<omniruntime::type::DataTypeId> inputs;
    std::vector<const char *> inputNames;
    const char *outputName = nullptr;
};

std::vector<Signature> &Signatures();
std::unique_ptr<omniruntime::vectorization::VectorFunction> MakeScalarFunction(const Signature &signature);
std::unique_ptr<omniruntime::vectorization::VectorFunction> MakeSortNbMrList();
} // namespace mae::udf
