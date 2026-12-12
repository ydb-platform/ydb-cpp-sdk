#pragma once

#include "odbc_compat.h"

#include <cstddef>
#include <optional>

namespace NYdb::NOdbc {

struct TFetchResult {
    SQLULEN Rows = 0;
    bool OverlappedStart = false;
};

class TCursorWindow {
public:
    explicit TCursorWindow(size_t totalRows = 0);

    TFetchResult Fetch(
        SQLSMALLINT orientation,
        SQLLEN offset,
        SQLULEN rowsetSize,
        SQLULEN maxRows);
    std::optional<size_t> Resolve(SQLULEN row) const;
    SQLULEN RowNumber() const;
    bool IsBlockFetch() const { return Position_ == EPosition::Rowset && PreviousRowsetSize_ > 1; }

private:
    enum class EPosition {
        Before,
        Rowset,
        After,
    };

    class TPositionResolver;

    void SetBoundary(EPosition position);

    size_t TotalRows_ = 0;
    EPosition Position_ = EPosition::Before;
    size_t Start_ = 0;
    size_t Size_ = 0;
    size_t PreviousRowsetSize_ = 0;
};

} // namespace NYdb::NOdbc
