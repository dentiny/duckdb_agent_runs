#include "agent_runs_embedded_migrations.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "schema_migration.hpp"

namespace duckdb {
namespace {

struct MigrateSchemaBindData : TableFunctionData {
	Identifier catalog;
};

struct MigrateSchemaState : GlobalTableFunctionState {
	bool done = false;
};

//! Order the bundled migration SQL by version without copying its contents.
map<int32_t, std::string_view> GetSchemaMigrations() {
	map<int32_t, std::string_view> migrations;
	for (const auto &migration : AGENT_RUNS_MIGRATIONS) {
		auto version = Value(string(migration.filename.substr(0, migration.filename.size() - 4))).GetValue<int32_t>();
		migrations.emplace(version, migration.sql);
	}
	return migrations;
}

//! Execute all statements and surface any failure so the owning transaction rolls back.
void ExecuteMigrationSQL(Connection &connection, std::string_view sql) {
	auto result = connection.Query(string(sql));
	for (auto current = result.get(); current; current = current->next.get()) {
		current->ThrowIfError();
	}
}

//! Apply pending SQL and version records within the owning transaction and return the latest version.
int32_t ApplySchemaMigrations(Connection &connection) {
	auto name = GetAgentRunsName(*connection.context, "schema_migrations");
	if (!Catalog::GetEntry<TableCatalogEntry>(*connection.context, name, OnEntryNotFound::RETURN_NULL)) {
		ExecuteMigrationSQL(connection, AGENT_RUNS_SCHEMA_SQL);
	}
	auto result = connection.Query(StringUtil::Format("SELECT coalesce(max(version), 0) FROM %s", name.ToString()));
	result->ThrowIfError();
	auto applied = result->Fetch()->GetValue(0, 0).GetValue<int32_t>();
	auto migrations = GetSchemaMigrations();
	auto latest = migrations.rbegin()->first;
	if (applied > latest) {
		throw InvalidInputException("Catalog schema version %d is newer than supported version %d", applied, latest);
	}
	for (auto it = migrations.upper_bound(applied); it != migrations.end(); ++it) {
		const auto &[version, sql] = *it;
		ExecuteMigrationSQL(connection, sql);
		auto record =
		    connection.Query(StringUtil::Format("INSERT INTO %s (version, sql) VALUES (?, ?)", name.ToString()),
		                     Value::INTEGER(version), Value(string(sql)));
		record->ThrowIfError();
	}
	return latest;
}

unique_ptr<FunctionData> BindMigrateSchema(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = make_uniq<MigrateSchemaBindData>();
	for (auto &parameter : input.named_parameters) {
		if (parameter.first.GetIdentifierName() == "catalog") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("catalog must not be NULL");
			}
			auto catalog_name = StringValue::Get(parameter.second);
			if (catalog_name.empty()) {
				throw InvalidInputException("catalog must not be empty");
			}
			data->catalog = Identifier(std::move(catalog_name));
		}
	}
	if (data->catalog.empty()) {
		data->catalog = DatabaseManager::GetDefaultDatabase(context);
	}
	types = {LogicalType::VARCHAR, LogicalType::INTEGER};
	names = {"catalog", "schema_version"};
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> InitMigrateSchema(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<MigrateSchemaState>();
}

void MigrateSchemaFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<MigrateSchemaState>();
	if (state.done) {
		return;
	}
	const auto &catalog = input.bind_data->Cast<MigrateSchemaBindData>().catalog;
	auto version = MigrateAgentRunsSchema(*context.db, catalog);
	output.data[0].Append(Value(catalog.GetIdentifierName()));
	output.data[1].Append(Value::INTEGER(version));
	output.CheckCardinality(1);
	state.done = true;
}

} // namespace

QualifiedName GetAgentRunsName(ClientContext &context, std::string_view name) {
	return QualifiedName(DatabaseManager::GetDefaultDatabase(context), /*schema=*/Identifier("agent_runs"),
	                     Identifier(name));
}

int32_t MigrateAgentRunsSchema(DatabaseInstance &database, const Identifier &catalog) {
	Connection connection(database);
	if (!catalog.empty()) {
		auto use_result = connection.Query(StringUtil::Format("USE %s", SQLIdentifier::ToString(catalog)));
		use_result->ThrowIfError();
	}
	connection.BeginTransaction();
	// Connection destruction rolls back the entire batch on failure, including its version records.
	auto version = ApplySchemaMigrations(connection);
	connection.Commit();
	return version;
}

void MigrateAgentRunsSchema(DatabaseInstance &database) {
	MigrateAgentRunsSchema(database, DatabaseManager::Get(database).GetDefaultDatabase());
}

void RegisterSchemaMigration(ExtensionLoader &loader) {
	TableFunction function("migrate_agent_runs_schema", {}, MigrateSchemaFunction, BindMigrateSchema,
	                       InitMigrateSchema);
	function.GetSignature().WithTypedKwargs("options",
	                                        [](TypedKwargs &options) { options.Add("catalog", LogicalType::VARCHAR); });
	loader.RegisterFunction(function);
}

} // namespace duckdb
