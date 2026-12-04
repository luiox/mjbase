#include "mjbase/project/analysis_db.hpp"

#include "mjbase/project/analysis_db/detail/connection.hpp"
#include "mjbase/project/analysis_db/detail/sqlite.hpp"

namespace mjbase::project {

AnalysisDb::AnalysisDb(std::unique_ptr<db_detail::Connection> connection) noexcept
    : connection_(std::move(connection))
{
}

AnalysisDb::AnalysisDb(AnalysisDb&&) noexcept            = default;
AnalysisDb& AnalysisDb::operator=(AnalysisDb&&) noexcept = default;
AnalysisDb::~AnalysisDb()                                = default;

db_detail::Connection* AnalysisDb::connection() const noexcept
{
    return connection_.get();
}

ca::Result<AnalysisDb, AnalysisDbError> AnalysisDb::open(const ca::str::Utf8StringRef& path,
                                                         AnalysisDbOpenMode            mode)
{
    auto opened = db_detail::Connection::open(path, mode);
    if (opened.is_err()) return db_detail::errorOf(std::move(opened));
    return ca::Ok(AnalysisDb(std::move(opened).unwrap()));
}

}   // namespace mjbase::project
