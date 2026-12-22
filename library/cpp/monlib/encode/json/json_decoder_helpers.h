#pragma once

#include "json.h"

#include <library/cpp/json/json_reader.h>

#include <rapidjson/memorystream.h>

namespace NMonitoring::NPrivate {

    void SkipMetricsArray(rapidjson::MemoryStream& stream, ECommonDataParsingStrategy strategy) noexcept;
    bool ReadJson(rapidjson::MemoryStream& stream, NJson::TJsonCallbacks* callbacks);

} // namespace NMonitoring::NPrivate
