// MAE UDF interfaces. Each implementation is in its corresponding UDF*.cpp.
#pragma once

#include "udf/UdfCommon.h"

namespace mae::udf {
Int CalcImeisvType(Binary input);
Long ExtractGNodeBSigUTCTime(Long timestamp, Int offset, Int adjust);
Int ExtractTacFromIMEISV(Binary input, Int method, Int start, Int end);
String GenCGIStr(Long input);
Long GenCgi(Long plmnId, Long neId, Int cellId);
Long GenNeId(Int input);
Long GenNrCellKey(Long node, Long cell);
Int GetChangeMrCnt(Int cause);
Int GetChangeAbnormalMrCnt(Int cause, Int result);
Int GetModifyMrCnt(Int cause, Long node, Int cell, Int pci, Int frequency);
Int GetModifyAbnormalMrCnt(Int cause, Int result, Long node, Int cell, Int pci, Int frequency);
Int ScalaGetChangeMrCnt(Int cause);
Int ScalaGetChangeAbnormalMrCnt(Int cause, Int result);
Int ScalaGetModifyMrCnt(Int cause, bool targetEffective);
Int ScalaGetModifyAbnormalMrCnt(Int cause, Int result, bool targetEffective);
bool IsScalaNrTargetEffective(Long node, Int cell, Int pci, Int frequency);
String ShardByLonLat(Long longitude, Long latitude);
Int TranferDRsrp(Int value);
Int TranferDRsrq(Int value);
Int TranferDSinr(Int value);
} // namespace mae::udf
