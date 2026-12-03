/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: LIKE function implementation.
 */

#include "Like.h"
#include "vector/vector.h"
#include "util/utf8_util.h"
#include <codecvt>
#include <locale>
#include <memory>
#include <optional>

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;

namespace {
constexpr char kLikeWildcardMany = '%';
constexpr char kLikeWildcardOne = '_';

/// Default SQL escape (Spark / 2-arg LIKE).
constexpr char kDefaultEscapeBytes[] = "\\";
constexpr std::string_view kDefaultLikeEscape(kDefaultEscapeBytes, 1);

static std::wstring ToWideString(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    std::wstring_convert<std::codecvt_utf8<wchar_t>> convert;
    return convert.from_bytes(text.data(), text.data() + text.size());
}

/// Spark / Substrait may pass ESCAPE as CHAR(n): '/' padded with trailing ASCII spaces — trim before validation.
static std::string_view RTrimAsciiSpaces(std::string_view s) {
    while (!s.empty() && s.back() == ' ') {
        s.remove_suffix(1);
    }
    return s;
}

static bool ValidateSingleCharEscape(std::string_view esc, std::string_view& outSeq) {
    esc = RTrimAsciiSpaces(esc);
    if (esc.empty()) {
        return false;
    }
    int32_t cps = omniruntime::Utf8Util::CountCodePoints(esc.data(), static_cast<int32_t>(esc.size()));
    if (cps != 1) {
        return false;
    }
    outSeq = esc;
    return true;
}

enum class LikeTokenKind { Literal, One, Many };

struct LikeToken {
    LikeTokenKind kind;
    wchar_t value;
};

static std::vector<LikeToken> PrepareLikePattern(std::string_view pattern, std::string_view escape) {
    const auto wide = ToWideString(pattern);
    const auto escapeChar = ToWideString(escape);
    std::vector<LikeToken> tokens;
    tokens.reserve(wide.size());
    for (size_t i = 0; i < wide.size(); ++i) {
        const auto ch = wide[i];
        if (!escapeChar.empty() && ch == escapeChar.front()) {
            // An escape at the end is a literal escape character.
            const auto literal = i + 1 < wide.size() ? wide[++i] : ch;
            tokens.push_back({LikeTokenKind::Literal, literal});
        } else if (ch == kLikeWildcardMany) {
            if (tokens.empty() || tokens.back().kind != LikeTokenKind::Many) {
                tokens.push_back({LikeTokenKind::Many, 0});
            }
        } else if (ch == kLikeWildcardOne) {
            tokens.push_back({LikeTokenKind::One, 0});
        } else {
            tokens.push_back({LikeTokenKind::Literal, ch});
        }
    }
    return tokens;
}

static bool MatchesWildcard(wchar_t ch) {
    // Match the line-terminator behavior of the previous wide ECMAScript dot.
    return ch != L'\n' && ch != L'\r' && ch != L'\u2028' && ch != L'\u2029';
}

static bool MatchLike(std::string_view input, const std::vector<LikeToken>& tokens) {
    const auto text = ToWideString(input);
    size_t rowPos = 0;
    size_t tokenPos = 0;
    size_t lastPercent = std::wstring_view::npos;
    size_t percentEnd = 0;
    // Only the most recent percent needs to be extended. Each extension consumes
    // one more character and retries at most the remaining pattern, O(text * pattern).
    while (rowPos < text.size()) {
        if (tokenPos < tokens.size()) {
            const auto& token = tokens[tokenPos];
            if (token.kind == LikeTokenKind::Many) {
                lastPercent = tokenPos++;
                percentEnd = rowPos;
                continue;
            }
            const auto ch = text[rowPos];
            if (token.kind == LikeTokenKind::One ? MatchesWildcard(ch) : ch == token.value) {
                ++rowPos;
                ++tokenPos;
                continue;
            }
        }
        if (lastPercent == std::wstring_view::npos || percentEnd == text.size() ||
            !MatchesWildcard(text[percentEnd])) {
            return false;
        }
        rowPos = ++percentEnd;
        tokenPos = lastPercent + 1;
    }
    while (tokenPos < tokens.size() && tokens[tokenPos].kind == LikeTokenKind::Many) {
        ++tokenPos;
    }
    return tokenPos == tokens.size();
}

}  // namespace

void LikeFunction::Apply(std::stack<BaseVector*>& args, const DataTypePtr& outputType,
                         BaseVector*& result, ExecutionContext* context) const {
    if (argumentCount_ != 2 && argumentCount_ != 3) {
        OMNI_THROW("Like function Error", "Invalid LIKE function registration arity: {}", argumentCount_);
    }
    if (args.size() < static_cast<size_t>(argumentCount_)) {
        OMNI_THROW("Like function Error", "LIKE requires {} arguments; got {}", argumentCount_, args.size());
    }
    std::unique_ptr<BaseVector> escape;
    if (argumentCount_ == 3) {
        escape.reset(args.top());
        args.pop();
    }
    std::unique_ptr<BaseVector> pattern(args.top());
    args.pop();
    std::unique_ptr<BaseVector> input(args.top());
    args.pop();
    std::unique_ptr<BaseVector> output(VectorHelper::CreateFlatVector(outputType->GetId(), input->GetSize()));
    ApplyLike(input.get(), pattern.get(), escape.get(), output.get());
    result = output.release();
}

void LikeFunction::ApplyLike(BaseVector* strVec, BaseVector* patternVec, BaseVector* escapeVec, BaseVector* result) {
    const int32_t size = strVec->GetSize();
    const bool constantInput = strVec->GetEncoding() == OMNI_ENCODING_CONST;
    const bool constantPattern = patternVec->GetEncoding() == OMNI_ENCODING_CONST;
    const bool constantEscape = escapeVec == nullptr || escapeVec->GetEncoding() == OMNI_ENCODING_CONST;
    if ((constantPattern && patternVec->IsNull(0)) ||
        (escapeVec != nullptr && constantEscape && escapeVec->IsNull(0))) {
        for (int32_t row = 0; row < size; ++row) {
            result->SetNull(row);
        }
        return;
    }

    std::string_view escape = kDefaultLikeEscape;
    if (constantEscape && escapeVec != nullptr &&
        !ValidateSingleCharEscape(GetStringValueFromVector(escapeVec, 0), escape)) {
        OMNI_THROW("Like function Error", "Escape string must be a single character");
    }

    std::optional<std::vector<LikeToken>> prepared;
    for (int32_t row = 0; row < size; ++row) {
        if (strVec->IsNull(constantInput ? 0 : row) || (!constantPattern && patternVec->IsNull(row)) ||
            (!constantEscape && escapeVec->IsNull(row))) {
            result->SetNull(row);
            continue;
        }
        if (!constantEscape && !ValidateSingleCharEscape(GetStringValueFromVector(escapeVec, row), escape)) {
            OMNI_THROW("Like function Error", "Escape string must be a single character");
        }
        const auto input = GetStringValueFromVector(strVec, row);
        const auto pattern = GetStringValueFromVector(patternVec, row);
        if (constantPattern && constantEscape) {
            if (!prepared) {
                prepared.emplace(PrepareLikePattern(pattern, escape));
            }
            SetBooleanValueToVector(result, row, MatchLike(input, *prepared));
        } else {
            SetBooleanValueToVector(result, row, MatchLike(input, PrepareLikePattern(pattern, escape)));
        }
    }
}

std::string_view LikeFunction::GetStringValueFromVector(BaseVector* vec, int32_t row) {
    Encoding encoding = vec->GetEncoding();
    if (encoding == OMNI_ENCODING_CONST) {
        auto* constVec = static_cast<ConstVector<std::string_view>*>(vec);
        return constVec->GetConstValue();
    }
    if (encoding == OMNI_FLAT) {
        auto* flatVec = static_cast<Vector<LargeStringContainer<std::string_view>>*>(vec);
        return flatVec->GetValue(row);
    }
    if (encoding == OMNI_DICTIONARY) {
        auto* dictVec = static_cast<Vector<DictionaryContainer<std::string_view, LargeStringContainer>>*>(vec);
        return dictVec->GetValue(row);
    }
    OMNI_THROW("Like function Error", "Unsupported encoding type for string");
}

void LikeFunction::SetBooleanValueToVector(BaseVector* vec, int32_t row, bool value) {
    auto* resultVec = static_cast<Vector<bool>*>(vec);
    resultVec->SetValue(row, value);
}
}  // namespace omniruntime::vectorization
