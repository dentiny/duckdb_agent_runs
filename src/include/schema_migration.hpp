#pragma once

#include <string_view>

namespace duckdb {

class ClientContext;
class DatabaseInstance;
class ExtensionLoader;
class Identifier;
struct QualifiedName;

//! Qualify metadata in the session's active catalog (respecting USE) and fixed agent_runs schema.
QualifiedName GetAgentRunsName(ClientContext &context, std::string_view name);

//! Check the recorded schema version on extension load and atomically apply pending migrations.
void MigrateAgentRunsSchema(DatabaseInstance &database);

//! Check the recorded schema version in a specific attached catalog and atomically apply pending migrations.
int32_t MigrateAgentRunsSchema(DatabaseInstance &database, const Identifier &catalog);

//! Register the migrate_agent_runs_schema() table function for migrating attached catalogs.
void RegisterSchemaMigration(ExtensionLoader &loader);

} // namespace duckdb
