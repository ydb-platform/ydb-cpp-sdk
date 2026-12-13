#include "descriptor.h"

#include "connection.h"
#include "statement.h"
#include "utils/diag.h"
#include "utils/sql_type_map.h"

#include <algorithm>

namespace NYdb::NOdbc {
namespace {

SQLPOINTER Offset(SQLPOINTER pointer, SQLULEN offset, SQLULEN index, SQLULEN stride) {
    return pointer
        ? static_cast<unsigned char*>(pointer) + offset + index * stride
        : nullptr;
}

bool IsCharacter(SQLSMALLINT type) {
    return type == SQL_CHAR || type == SQL_VARCHAR || type == SQL_LONGVARCHAR
        || type == SQL_WCHAR || type == SQL_WVARCHAR || type == SQL_WLONGVARCHAR;
}

SQLSMALLINT DateTimeCode(SQLSMALLINT type) {
    switch (type) {
        case SQL_TYPE_DATE: return SQL_CODE_DATE;
        case SQL_TYPE_TIME: return SQL_CODE_TIME;
        case SQL_TYPE_TIMESTAMP: return SQL_CODE_TIMESTAMP;
        default: return 0;
    }
}

SQLSMALLINT DateTimeType(SQLSMALLINT code) {
    switch (code) {
        case SQL_CODE_DATE: return SQL_TYPE_DATE;
        case SQL_CODE_TIME: return SQL_TYPE_TIME;
        case SQL_CODE_TIMESTAMP: return SQL_TYPE_TIMESTAMP;
        default: return SQL_DATETIME;
    }
}

std::string TypeName(SQLSMALLINT type) {
    const TSqlTypeSpec* spec = FindSqlTypeSpec(type);
    return spec ? std::string(spec->Name) : "";
}

template<typename T>
SQLRETURN WriteScalar(SQLPOINTER value, T scalar) {
    *static_cast<T*>(value) = scalar;
    return SQL_SUCCESS;
}

template<typename T, typename U>
void WriteIf(T* output, U value) {
    if (output) {
        *output = static_cast<T>(value);
    }
}

using TRecordProperties = TScalarProperties<
    TScalarProperty<SQL_DESC_TYPE, &TDescRecord::Type, false, true>,
    TScalarProperty<SQL_DESC_CONCISE_TYPE, &TDescRecord::Type>,
    TScalarProperty<SQL_DESC_LENGTH, &TDescRecord::Length>,
    TScalarProperty<SQL_DESC_OCTET_LENGTH, &TDescRecord::OctetLength>,
    TScalarProperty<SQL_DESC_PRECISION, &TDescRecord::Precision>,
    TScalarProperty<SQL_DESC_SCALE, &TDescRecord::Scale>,
    TScalarProperty<SQL_DESC_NULLABLE, &TDescRecord::Nullable>,
    TScalarProperty<SQL_DESC_PARAMETER_TYPE, &TDescRecord::ParameterType>,
    TScalarProperty<SQL_DESC_DATA_PTR, &TDescRecord::DataPtr>,
    TScalarProperty<SQL_DESC_INDICATOR_PTR, &TDescRecord::IndicatorPtr>,
    TScalarProperty<SQL_DESC_OCTET_LENGTH_PTR, &TDescRecord::OctetLengthPtr>>;

} // namespace

TDescriptor::TDescriptor(TConnection* conn, EDescType type, TStatement* resultOwner)
    : THandle(conn)
    , Type_(type)
    , ResultOwner_(resultOwner) {}

void TDescriptor::Snapshot(TDescriptorState& state, uint64_t& generation) const {
    std::lock_guard lock(OperationMutex_);
    SnapshotUnlocked(state, generation);
}

void TDescriptor::SnapshotUnlocked(TDescriptorState& state, uint64_t& generation) const {
    state = static_cast<const TDescriptorState&>(*this);
    generation = GetGeneration();
}

void TDescriptor::SnapshotHeader(TDescriptorState& state, uint64_t& generation) const {
    std::lock_guard lock(OperationMutex_);
    // The implementation row descriptor is consumed only for status outputs.
    state.Header_ = Header_;
    generation = GetGeneration();
}

void TDescriptor::Clear() {
    std::lock_guard lock(OperationMutex_);
    ClearRecords();
}

TDescRecord& TDescriptor::Record(SQLSMALLINT number) {
    if (number < 1) {
        throw TOdbcException("07009", 0, "Invalid descriptor index");
    }
    if (Records_.size() < static_cast<size_t>(number)) {
        Records_.resize(static_cast<size_t>(number));
    }
    Changed();
    TDescRecord& record = Records_[static_cast<size_t>(number - 1)];
    Activate(record);
    return record;
}

void TDescriptor::Activate(TDescRecord& record) const {
    if (!record.Active && Type_ != EDescType::ImpParam && Type_ != EDescType::ImpRow) {
        record.Type = SQL_C_DEFAULT;
    }
    record.Active = true;
}

const TDescRecord* TDescriptorState::FindRecord(SQLSMALLINT number) const noexcept {
    if (number < 1 || static_cast<size_t>(number) > Records_.size()) {
        return nullptr;
    }
    const TDescRecord& record = Records_[static_cast<size_t>(number - 1)];
    return record.Active ? &record : nullptr;
}

void TDescriptor::RemoveRecord(SQLSMALLINT number) {
    if (number > 0 && static_cast<size_t>(number) <= Records_.size()) {
        Records_[static_cast<size_t>(number - 1)] = {};
        while (!Records_.empty() && !Records_.back().Active) {
            Records_.pop_back();
        }
        Changed();
    }
}

SQLSMALLINT TDescriptorState::GetRecordCount() const noexcept {
    return static_cast<SQLSMALLINT>(Records_.size());
}

TResolvedBinding TDescriptorState::ResolveBinding(
    const TDescRecord& record, SQLULEN index, bool useOffset, SQLSMALLINT cType) const noexcept {
    const SQLULEN offset = useOffset && Header_.BindOffsetPtr ? *Header_.BindOffsetPtr : 0;
    const SQLULEN dataStride = Header_.BindType == SQL_BIND_BY_COLUMN
        ? GetCTypeSize(cType == SQL_C_DEFAULT ? record.Type : cType, record.OctetLength) : Header_.BindType;
    const SQLULEN lengthStride = Header_.BindType == SQL_BIND_BY_COLUMN
        ? sizeof(SQLLEN) : Header_.BindType;
    return {
        Offset(record.DataPtr, offset, index, dataStride),
        static_cast<SQLLEN*>(Offset(record.IndicatorPtr, offset, index, lengthStride)),
        static_cast<SQLLEN*>(Offset(record.OctetLengthPtr, offset, index, lengthStride)),
    };
}

void TDescriptor::Changed(bool schema) {
    if (schema) {
        ++SchemaGeneration_;
    }
    Generation_.fetch_add(1, std::memory_order_relaxed);
}

SQLRETURN TDescriptor::GetDescField(SQLSMALLINT recNumber, SQLSMALLINT field, SQLPOINTER value,
                                    SQLINTEGER bufferLength, SQLINTEGER* lengthPtr) {
    const bool stringField = field == SQL_DESC_BASE_COLUMN_NAME || field == SQL_DESC_NAME
        || field == SQL_DESC_TYPE_NAME || field == SQL_DESC_LOCAL_TYPE_NAME
        || field == SQL_DESC_LITERAL_PREFIX || field == SQL_DESC_LITERAL_SUFFIX;
    if (!value && (!stringField || !lengthPtr)) {
        return Diag::AddNullPointer(*this);
    }
    if (field == SQL_DESC_ALLOC_TYPE) {
        return WriteScalar(value, static_cast<SQLSMALLINT>(
            Type_ == EDescType::Explicit ? SQL_DESC_ALLOC_USER : SQL_DESC_ALLOC_AUTO));
    }
    if (field == SQL_DESC_COUNT) {
        return WriteScalar(value, GetRecordCount());
    }
    if (field == SQL_DESC_BIND_TYPE) {
        return WriteScalar(value, static_cast<SQLUINTEGER>(GetBindType()));
    }
    if (auto result = THeaderProperties::Get(field, Header_, value)) {
        return *result;
    }

    const TDescRecord* record = FindRecord(recNumber);
    if (!record) {
        return recNumber > GetRecordCount()
            ? SQL_NO_DATA
            : AddError("07009", 0, "Invalid descriptor index");
    }
    if (auto result = TRecordProperties::Get(field, *record, value)) {
        return *result;
    }
    switch (field) {
        case SQL_DESC_DISPLAY_SIZE:
            return WriteScalar(value, GetDisplaySize(record->Type, record->Length, record->Unsigned));
        case SQL_DESC_BASE_COLUMN_NAME:
            return Diag::WriteString<Diag::EStringWriteMode::Descriptor>(this, "", value, bufferLength, lengthPtr);
        case SQL_DESC_NAME:
            return Diag::WriteString<Diag::EStringWriteMode::Descriptor>(
                this, record->Name, value, bufferLength, lengthPtr);
        case SQL_DESC_TYPE_NAME:
        case SQL_DESC_LOCAL_TYPE_NAME:
            return Diag::WriteString<Diag::EStringWriteMode::Descriptor>(
                this, TypeName(record->Type), value, bufferLength, lengthPtr);
        case SQL_DESC_LITERAL_PREFIX:
        case SQL_DESC_LITERAL_SUFFIX:
            return Diag::WriteString<Diag::EStringWriteMode::Descriptor>(this,
                IsCharacter(record->Type) || DateTimeCode(record->Type) ? "'" : "",
                value, bufferLength, lengthPtr);
        case SQL_DESC_TYPE:
            return WriteScalar(value, static_cast<SQLSMALLINT>(
                DateTimeCode(record->Type) ? SQL_DATETIME : record->Type));
        case SQL_DESC_DATETIME_INTERVAL_CODE:
            return WriteScalar(value, DateTimeCode(record->Type));
        case SQL_DESC_CASE_SENSITIVE:
            return WriteScalar(value, static_cast<SQLINTEGER>(IsCharacter(record->Type)));
        case SQL_DESC_FIXED_PREC_SCALE:
            return WriteScalar(value, static_cast<SQLSMALLINT>(
                record->Type == SQL_DECIMAL || record->Type == SQL_NUMERIC));
        case SQL_DESC_SEARCHABLE:
            return WriteScalar(value, static_cast<SQLSMALLINT>(SQL_SEARCHABLE));
        case SQL_DESC_UNNAMED:
            return WriteScalar(value, static_cast<SQLSMALLINT>(
                record->Name.empty() ? SQL_UNNAMED : SQL_NAMED));
        case SQL_DESC_UNSIGNED:
            return WriteScalar(value, static_cast<SQLSMALLINT>(record->Unsigned ? SQL_TRUE : SQL_FALSE));
        case SQL_DESC_UPDATABLE:
            return WriteScalar(value, static_cast<SQLSMALLINT>(SQL_ATTR_READONLY));
        default: return Diag::AddNotImplemented(*this);
    }
}

SQLRETURN TDescriptor::GetDescRec(SQLSMALLINT recNumber, SQLCHAR* name, SQLSMALLINT bufferLength,
                                  SQLSMALLINT* nameLengthPtr, SQLSMALLINT* typePtr,
                                  SQLSMALLINT* subTypePtr, SQLLEN* lengthPtr,
                                  SQLSMALLINT* precisionPtr, SQLSMALLINT* scalePtr,
                                  SQLSMALLINT* nullablePtr) {
    const TDescRecord* record = FindRecord(recNumber);
    if (!record) {
        return recNumber > GetRecordCount()
            ? SQL_NO_DATA
            : AddError("07009", 0, "Invalid descriptor index");
    }
    SQLSMALLINT nameLength = 0;
    SQLRETURN result = SQL_SUCCESS;
    if (name) {
        result = Diag::WriteString<Diag::EStringWriteMode::Descriptor>(
            this, record->Name, name, bufferLength, &nameLength);
    } else {
        nameLength = static_cast<SQLSMALLINT>(record->Name.size());
    }
    WriteIf(nameLengthPtr, nameLength);
    WriteIf(typePtr, DateTimeCode(record->Type) ? SQL_DATETIME : record->Type);
    WriteIf(subTypePtr, DateTimeCode(record->Type));
    WriteIf(lengthPtr, record->OctetLength);
    WriteIf(precisionPtr, record->Precision);
    WriteIf(scalePtr, record->Scale);
    WriteIf(nullablePtr, record->Nullable);
    return result;
}

SQLRETURN TDescriptor::SetDescField(SQLSMALLINT recNumber, SQLSMALLINT field, SQLPOINTER value,
                                    SQLINTEGER bufferLength) {
    if (Type_ == EDescType::ImpRow && field != SQL_DESC_ARRAY_STATUS_PTR && field != SQL_DESC_ROWS_PROCESSED_PTR) {
        return AddError("HY016", 0, "Cannot modify an implementation row descriptor");
    }
    switch (field) {
        case SQL_DESC_COUNT: {
            const auto count = static_cast<SQLSMALLINT>(reinterpret_cast<intptr_t>(value));
            if (count < 0) {
                return AddError("HY024", 0, "Invalid SQL_DESC_COUNT value");
            }
            Records_.resize(static_cast<size_t>(count));
            Changed();
            for (auto& record : Records_) {
                Activate(record);
            }
            return SQL_SUCCESS;
        }
        case SQL_DESC_ARRAY_SIZE: {
            const auto size = static_cast<SQLULEN>(reinterpret_cast<uintptr_t>(value));
            if (size == 0) {
                return AddError("HY024", 0, "Invalid SQL_DESC_ARRAY_SIZE value");
            }
            Header_.ArraySize = size;
            Changed(false);
            return SQL_SUCCESS;
        }
        default: break;
    }
    if (THeaderProperties::Set(field, Header_, value)) {
        Changed(false);
        return SQL_SUCCESS;
    }

    if (field == SQL_DESC_DATETIME_INTERVAL_CODE) {
        const auto type = DateTimeType(static_cast<SQLSMALLINT>(reinterpret_cast<intptr_t>(value)));
        const auto* existing = FindRecord(recNumber);
        if (type == SQL_DATETIME || !existing
            || (existing->Type != SQL_DATETIME && !DateTimeCode(existing->Type))) {
            return AddError("HY021", 0, "Inconsistent descriptor datetime type");
        }
        auto& record = Record(recNumber);
        record.Type = type;
        record.Inferred = false;
        record.ClearDataBinding();
        return SQL_SUCCESS;
    }
    if (TRecordProperties::CanSet(field)) {
        auto& record = Record(recNumber);
        TRecordProperties::Set(field, record, value);
        if (field == SQL_DESC_DATA_PTR) {
            record.IndicatorOnly = false;
        } else if (field != SQL_DESC_INDICATOR_PTR && field != SQL_DESC_OCTET_LENGTH_PTR) {
            record.ClearDataBinding();
        }
        if (field == SQL_DESC_TYPE || field == SQL_DESC_CONCISE_TYPE) {
            record.Inferred = false;
        }
        return SQL_SUCCESS;
    }
    if (field == SQL_DESC_NAME) {
        if (!value) {
            return Diag::AddNullPointer(*this);
        }
        if (bufferLength < 0 && bufferLength != SQL_NTS) {
            return Diag::AddInvalidBufferLength(*this);
        }
        std::string name = bufferLength == SQL_NTS
            ? std::string(static_cast<const char*>(value))
            : std::string(static_cast<const char*>(value), static_cast<size_t>(bufferLength));
        auto& record = Record(recNumber);
        record.Name = std::move(name);
        record.ClearDataBinding();
        return SQL_SUCCESS;
    }
    return Diag::AddNotImplemented(*this);
}

SQLRETURN TDescriptor::SetDescRec(SQLSMALLINT recNumber, SQLSMALLINT type, SQLSMALLINT subType,
                                  SQLLEN length, SQLSMALLINT precision, SQLSMALLINT scale,
                                  SQLPOINTER dataPtr, SQLLEN* stringLengthPtr,
                                  SQLLEN* indicatorPtr) {
    if (Type_ == EDescType::ImpRow) {
        return AddError("HY016", 0, "Cannot modify an implementation row descriptor");
    }
    if (type == SQL_DATETIME) {
        type = DateTimeType(subType);
    }
    TDescRecord& record = Record(recNumber);
    record.Type = type;
    record.Inferred = false;
    record.Length = length;
    record.OctetLength = length;
    record.Precision = precision;
    record.Scale = scale;
    record.DataPtr = dataPtr;
    record.IndicatorOnly = false;
    record.OctetLengthPtr = stringLengthPtr;
    record.IndicatorPtr = indicatorPtr;
    return SQL_SUCCESS;
}

SQLRETURN TDescriptor::Copy(SQLHDESC source, SQLHDESC target) {
    auto* src = CheckedHandle<TDescriptor>(source);
    auto* dst = CheckedHandle<TDescriptor>(target);
    if (!src || !dst) {
        return SQL_INVALID_HANDLE;
    }
    const auto sourceRef = src->GetParentRef();
    const auto targetRef = dst->GetParentRef();
    auto sourceLifecycle = src->GetConnection().LockShared(std::defer_lock);
    std::shared_lock<std::shared_mutex> targetLifecycle;
    if (&dst->GetConnection() != &src->GetConnection()) {
        targetLifecycle = dst->GetConnection().LockShared(std::defer_lock);
        std::lock(sourceLifecycle, targetLifecycle);
    } else {
        sourceLifecycle.lock();
    }
    if (!sourceRef.IsCurrent() || !targetRef.IsCurrent()) return SQL_INVALID_HANDLE;
    std::unique_lock<std::mutex> statementLock;
    if (auto* statement = src->GetResultOwner(); statement && dst->Type_ != EDescType::ImpRow) {
        statementLock = statement->LockOperation();
        try {
            statement->RefreshResultDescriptor();
        } catch (...) {
            auto lock = dst->LockOperation();
            dst->ClearErrors();
            return RecordCurrentException(*dst);
        }
    }
    std::unique_lock sourceLock(src->OperationMutex_, std::defer_lock);
    std::unique_lock targetLock(dst->OperationMutex_, std::defer_lock);
    if (src != dst) {
        std::lock(sourceLock, targetLock);
    } else {
        sourceLock.lock();
    }
    dst->ClearErrors();
    try {
        const auto result = src->CopyDesc(*dst);
        dst->SetLastReturnCode(result);
        return result;
    } catch (...) {
        return RecordCurrentException(*dst);
    }
}

SQLRETURN TDescriptor::CopyDesc(TDescriptor& target) {
    if (target.Type_ == EDescType::ImpRow) {
        return target.AddError("HY016", 0, "Cannot modify an implementation row descriptor");
    }
    if (&target == this) return SQL_SUCCESS;
    target.Changed();
    target.Header_ = Header_;
    target.Records_ = Records_;
    for (auto& record : target.Records_) {
        record.Inferred = false;
    }
    return SQL_SUCCESS;
}

} // namespace NYdb::NOdbc
