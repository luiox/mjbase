#include "mjbase/project/analysis_db/detail/schema.hpp"

#include <sqlite3.h>
#include <utility>

#include "mjbase/project/analysis_db/detail/sqlite.hpp"

namespace mjbase::project::db_detail {

const DdlGroup* const kSchemaGroups[] = {
    &kMetaDdl,
    &kEntryIdentityDdl,
    &kClassFactsDdl,
    &kReferenceFactsDdl,
    &kRenameOverlayDdl,
    &kMaskConfigDdl,
    &kProducerRegistryDdl,
    &kMethodVersionsDdl,
    &kClosureStoreDdl,
    &kConstantFacesDdl,
};
const ca::usize kSchemaGroupCount = sizeof(kSchemaGroups) / sizeof(kSchemaGroups[0]);

const SchemaMigration kSchemaMigrations[] = {
    {12, 13, &kConstantFacesDdl},
};
const ca::usize kSchemaMigrationCount =
    sizeof(kSchemaMigrations) / sizeof(kSchemaMigrations[0]);

ca::Result<void, AnalysisDbError> applyDdlGroup(sqlite3* db, const DdlGroup& group)
{
    for (ca::usize i = 0; i < group.count; ++i) {
        if (auto result = exec(db, group.statements[i]); result.is_err()) {
            return errorOf(std::move(result));
        }
    }
    return ca::Ok();
}

}   // namespace mjbase::project::db_detail
