#include <utility>

#include "mjbase/project/analysis_db/detail/facet.hpp"

#include "mjbase/project/analysis_db/detail/connection.hpp"
#include "mjbase/project/analysis_db/detail/sqlite.hpp"

namespace mjbase::project::db_detail {

bool Facet::isOpen() const noexcept
{
    const Connection* conn = connection();
    return conn != nullptr && conn->handle() != nullptr;
}

bool Facet::isReadOnly() const noexcept
{
    const Connection* conn = connection();
    return conn != nullptr && conn->isReadOnly();
}

ca::u32 Facet::schemaVersion() const noexcept
{
    const Connection* conn = connection();
    return conn != nullptr ? conn->schemaVersion() : 0;
}

ca::Result<void, AnalysisDbError> Facet::save()
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    return connection()->save();
}

ca::Result<void, AnalysisDbError> Facet::close()
{
    if (!isOpen()) return ca::Ok();
    return connection()->close();
}

sqlite3* Facet::handle() const noexcept
{
    const Connection* conn = connection();
    return conn != nullptr ? conn->handle() : nullptr;
}

ca::Result<void, AnalysisDbError> Facet::requireOpen() const
{
    if (!isOpen()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "database is not open"));
    }
    return ca::Ok();
}

ca::Result<void, AnalysisDbError> Facet::requireWritable() const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (isReadOnly()) {
        return ca::Err(makeError(AnalysisDbErrorKind::ReadOnly,
                                 "cannot write a read-only analysis database"));
    }
    return ca::Ok();
}

}   // namespace mjbase::project::db_detail
