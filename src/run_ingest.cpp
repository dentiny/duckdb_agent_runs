#include "dataset_util.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/type_catalog_entry.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/appender.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/planner/binder.hpp"
#include "run_ingest.hpp"
#include "schema_migration.hpp"

#include <atomic>
#include <string_view>

namespace duckdb {
namespace {

idx_t WorkerCount(DatabaseInstance &db, idx_t item_count) {
	return MaxValue<idx_t>(1, MinValue<idx_t>(item_count, MaxValue<idx_t>(1, db.NumberOfThreads())));
}

constexpr std::string_view JOBS_TABLE_NAME = "jobs";
constexpr std::string_view TRIALS_TABLE_NAME = "trials";
constexpr std::string_view FAILURE_CLEANUP_SETTING = "agent_runs_failure_cleanup";
constexpr std::string_view PENDING_DATASETS_STATE = "agent_runs_pending_datasets";

struct RunBindData : TableFunctionData {
	RunOptions options;
};

struct RunState : GlobalTableFunctionState {
	bool done = false;
};

//! Delete newly written datasets concurrently on rollback using one connection per worker.
class DeleteDatasetsWorkerTask : public BaseExecutorTask {
public:
	DeleteDatasetsWorkerTask(TaskExecutor &executor, DatabaseInstance &db, const ClientConfig &config,
	                         const vector<string> &uris, std::atomic<idx_t> &next_index)
	    : BaseExecutorTask(executor), db(db), config(config), uris(uris), next_index(next_index) {
	}

	void ExecuteTask() override {
		Connection connection(db);
		connection.context->config = config;
		while (true) {
			auto index = next_index.fetch_add(1, std::memory_order_relaxed);
			if (index >= uris.size()) {
				break;
			}
			DeleteLanceDataset(*connection.context, uris[index]);
		}
	}

	string TaskType() const override {
		return "DeleteDatasetsWorkerTask";
	}

private:
	DatabaseInstance &db;
	const ClientConfig &config;
	const vector<string> &uris;
	std::atomic<idx_t> &next_index;
};

//! Keep new trial datasets only if the transaction that inserted their metadata commits.
class PendingDatasets : public ClientContextState {
public:
	void Add(const vector<string> &new_uris) {
		uris.insert(uris.end(), new_uris.begin(), new_uris.end());
	}

	void TransactionCommit(MetaTransaction &, ClientContext &) override {
		uris.clear();
	}

	//! Also runs when COMMIT fails, so datasets never outlive their rolled-back metadata.
	void TransactionRollback(MetaTransaction &, ClientContext &context) override {
		auto pending = std::move(uris);
		uris.clear();
		if (pending.empty()) {
			return;
		}
		if (pending.size() == 1) {
			DeleteLanceDataset(context, pending[0]);
			return;
		}
		const auto workers = WorkerCount(*context.db, pending.size());
		std::atomic<idx_t> next_index {0};
		TaskExecutor executor(context);
		vector<unique_ptr<BaseExecutorTask>> tasks;
		tasks.reserve(workers);
		for (idx_t w = 0; w < workers; w++) {
			tasks.emplace_back(
			    make_uniq<DeleteDatasetsWorkerTask>(executor, *context.db, context.config, pending, next_index));
		}
		executor.ScheduleTasks(std::move(tasks));
		executor.WorkOnTasks();
	}

private:
	vector<string> uris;
};

//! Never clean a dataset that existed before this ingestion call.
void RequireNewDataset(ClientContext &context, const string &uri) {
	if (LanceDatasetExists(context, uri)) {
		throw InvalidInputException("Dataset already exists: %s", uri);
	}
}

//! Reuse one connection per worker across destination existence checks.
class RequireNewDatasetsWorkerTask : public BaseExecutorTask {
public:
	RequireNewDatasetsWorkerTask(TaskExecutor &executor, DatabaseInstance &db, const ClientConfig &config,
	                             const vector<string> &uris, std::atomic<idx_t> &next_index, std::atomic<bool> &failed)
	    : BaseExecutorTask(executor), db(db), config(config), uris(uris), next_index(next_index), failed(failed) {
	}

	void ExecuteTask() override {
		Connection connection(db);
		connection.context->config = config;
		try {
			while (!failed.load(std::memory_order_relaxed)) {
				auto index = next_index.fetch_add(1, std::memory_order_relaxed);
				if (index >= uris.size()) {
					break;
				}
				RequireNewDataset(*connection.context, uris[index]);
			}
		} catch (...) {
			failed.store(true, std::memory_order_relaxed);
			throw;
		}
	}

	string TaskType() const override {
		return "RequireNewDatasetsWorkerTask";
	}

private:
	DatabaseInstance &db;
	const ClientConfig &config;
	const vector<string> &uris;
	std::atomic<idx_t> &next_index;
	std::atomic<bool> &failed;
};

//! Reuse one connection per worker across trial trajectory conversions.
class ConvertTrialsWorkerTask : public BaseExecutorTask {
public:
	ConvertTrialsWorkerTask(TaskExecutor &executor, DatabaseInstance &db, const ClientConfig &config,
	                        const vector<RunRecord> &trials, const vector<string> &dataset_uris,
	                        std::atomic<idx_t> &next_index, std::atomic<bool> &failed)
	    : BaseExecutorTask(executor), db(db), config(config), trials(trials), dataset_uris(dataset_uris),
	      next_index(next_index), failed(failed) {
	}

	void ExecuteTask() override {
		Connection connection(db);
		connection.context->config = config;
		try {
			while (!failed.load(std::memory_order_relaxed)) {
				auto index = next_index.fetch_add(1, std::memory_order_relaxed);
				if (index >= trials.size()) {
					break;
				}
				auto sql = StringUtil::Format(
				    "COPY (SELECT * FROM read_atif(%s)) TO %s "
				    "(FORMAT LANCE, STORAGE_VERSION '2.2', COLUMN_COMPRESSION {"
				    "'steps.message.text': 'lz4', 'steps.observation.results.content.text': 'lz4'})",
				    SQLString::ToString(trials[index].trajectory_path), SQLString::ToString(dataset_uris[index]));
				auto result = connection.Query(sql);
				result->ThrowIfError();
			}
		} catch (...) {
			failed.store(true, std::memory_order_relaxed);
			throw;
		}
	}

	string TaskType() const override {
		return "ConvertTrialsWorkerTask";
	}

private:
	DatabaseInstance &db;
	const ClientConfig &config;
	const vector<RunRecord> &trials;
	const vector<string> &dataset_uris;
	std::atomic<idx_t> &next_index;
	std::atomic<bool> &failed;
};

//! Look up the existing schema type, including its nested config/result fields.
LogicalType GetMetadataType(ClientContext &context, std::string_view name) {
	return Catalog::GetEntry<TypeCatalogEntry>(context, GetAgentRunsName(context, name)).user_type;
}

//! Bind to the existing ml-infra table layout instead of creating or replacing user tables.
TableCatalogEntry &GetMetadataTable(ClientContext &context, std::string_view name, const vector<string> &columns,
                                    const vector<LogicalType> &types) {
	auto &table = Catalog::GetEntry<TableCatalogEntry>(context, GetAgentRunsName(context, name));
	if (table.GetColumns().GetColumnNames() != columns || table.GetTypes() != types) {
		throw BinderException("%s must use the typed ml-infra jobs/trials schema", string(name));
	}
	return table;
}

//! Require the pinned job table layout before appending.
TableCatalogEntry &GetJobsTable(ClientContext &context) {
	return GetMetadataTable(context, JOBS_TABLE_NAME, {"job_id", "job_name", "config", "result", "source_uri"},
	                        {LogicalType::UUID, LogicalType::VARCHAR, GetMetadataType(context, "job_config"),
	                         GetMetadataType(context, "job_result"), LogicalType::VARCHAR});
}

//! Require the pinned trial table layout before appending.
TableCatalogEntry &GetTrialsTable(ClientContext &context) {
	return GetMetadataTable(
	    context, TRIALS_TABLE_NAME,
	    {"trial_id", "job_id", "trial_name", "config", "result", "trajectory", "dataset_uri", "source_uri"},
	    {LogicalType::UUID, LogicalType::UUID, LogicalType::VARCHAR, GetMetadataType(context, "trial_config"),
	     GetMetadataType(context, "trial_result"), GetMetadataType(context, "trajectory_metadata"),
	     LogicalType::VARCHAR, LogicalType::VARCHAR});
}

//! Borrow a non-NULL VARCHAR argument while its Value remains alive.
std::string_view GetStringArgument(const Value &value, std::string_view name) {
	if (value.IsNull()) {
		throw InvalidInputException("%s must not be NULL", string(name));
	}
	return StringValue::Get(value);
}

//! Bind arguments and declare writes without reading files or changing tables.
unique_ptr<FunctionData> BindRun(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                 vector<Identifier> &names) {
	auto data = make_uniq<RunBindData>();
	data->options.source = GetStringArgument(input.inputs[0], "job_directory");
	for (auto &parameter : input.named_parameters) {
		std::string_view name = parameter.first.GetIdentifierName();
		if (name == "trajectory_destination") {
			data->options.trajectory_destination = GetStringArgument(parameter.second, "trajectory_destination");
		} else if (name == "format") {
			auto format = GetStringArgument(parameter.second, "format");
			if (format != "harbor") {
				throw InvalidInputException("Unsupported run format: %s", string(format));
			}
		}
	}
	auto &jobs = GetJobsTable(context);
	GetTrialsTable(context);
	if (input.binder) {
		auto &catalog = jobs.ParentCatalog();
		input.binder->GetStatementProperties().RegisterDBModify(catalog, context,
		                                                        DatabaseModificationType::INSERT_DATA);
	}
	types = {LogicalType::UUID, LogicalType::VARCHAR, LogicalType::UBIGINT};
	names = {"job_id", "job_name", "trials_ingested"};
	return std::move(data);
}

//! Execute each ingestion call once, regardless of output chunk requests.
unique_ptr<GlobalTableFunctionState> InitRun(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<RunState>();
}

//! Keep the stored URIs and the conversion destinations identical.
vector<string> GetTrialDatasetURIs(ClientContext &context, const RunOptions &options, const RunMetadata &metadata) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto root = options.trajectory_destination;
	if (!FileSystem::IsRemoteFile(root)) {
		root = fs.CanonicalizePath(root);
	}
	vector<string> uris;
	uris.reserve(metadata.trials.size());
	for (const auto &trial : metadata.trials) {
		uris.push_back(fs.JoinPath(root, StringUtil::Format("%s.lance", trial.id.ToString())));
	}
	return uris;
}

//! Append metadata with the current context so the caller's COMMIT/ROLLBACK governs both tables.
void InsertRunMetadata(ClientContext &context, const RunMetadata &metadata, const vector<string> &dataset_uris) {
	auto &jobs = GetJobsTable(context);
	auto job_types = jobs.GetTypes();
	InternalAppender job_appender(context, jobs);
	job_appender.AppendRow(metadata.job.id, Value(metadata.job.name), metadata.job.config.CastAs(context, job_types[2]),
	                       metadata.job.result.CastAs(context, job_types[3]), Value(metadata.job.source_uri));
	job_appender.Close();

	auto &trials = GetTrialsTable(context);
	auto trial_types = trials.GetTypes();
	InternalAppender trial_appender(context, trials);
	for (idx_t i = 0; i < metadata.trials.size(); i++) {
		const auto &trial = metadata.trials[i];
		trial_appender.AppendRow(
		    trial.id, metadata.job.id, Value(trial.name), trial.config.CastAs(context, trial_types[3]),
		    trial.result.CastAs(context, trial_types[4]), trial.trajectory.CastAs(context, trial_types[5]),
		    Value(dataset_uris[i]), Value(trial.source_uri));
	}
	trial_appender.Close();
}

//! Convert independent trial trajectories concurrently, then surface any task error to the caller.
void ConvertTrialTrajectories(ClientContext &context, const RunMetadata &metadata,
                              const vector<string> &dataset_uris) {
	if (metadata.trials.empty()) {
		return;
	}
	Value cleanup_value;
	if (!context.TryGetCurrentSetting(Identifier(FAILURE_CLEANUP_SETTING), cleanup_value)) {
		throw InternalException("Missing agent_runs_failure_cleanup setting");
	}
	const auto workers = WorkerCount(*context.db, dataset_uris.size());
	if (cleanup_value.GetValue<bool>()) {
		// Every destination is checked before any is registered, so cleanup never removes a preexisting dataset.
		std::atomic<idx_t> next_index {0};
		std::atomic<bool> failed {false};
		TaskExecutor checks(context);
		vector<unique_ptr<BaseExecutorTask>> check_tasks;
		check_tasks.reserve(workers);
		for (idx_t w = 0; w < workers; w++) {
			check_tasks.emplace_back(make_uniq<RequireNewDatasetsWorkerTask>(checks, *context.db, context.config,
			                                                                 dataset_uris, next_index, failed));
		}
		checks.ScheduleTasks(std::move(check_tasks));
		checks.WorkOnTasks();
		context.registered_state->GetOrCreate<PendingDatasets>(string(PENDING_DATASETS_STATE))->Add(dataset_uris);
	}
	std::atomic<idx_t> next_index {0};
	std::atomic<bool> failed {false};
	TaskExecutor executor(context);
	vector<unique_ptr<BaseExecutorTask>> tasks;
	tasks.reserve(workers);
	for (idx_t w = 0; w < workers; w++) {
		tasks.emplace_back(make_uniq<ConvertTrialsWorkerTask>(executor, *context.db, context.config, metadata.trials,
		                                                      dataset_uris, next_index, failed));
	}
	// On error, the executor drains running tasks before the transaction rollback deletes their outputs.
	executor.ScheduleTasks(std::move(tasks));
	executor.WorkOnTasks();
}

//! Read and append one job with its trials, returning one summary row.
void IngestRun(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<RunState>();
	if (state.done) {
		return;
	}
	if (!Settings::Get<EnableExternalAccessSetting>(context)) {
		throw PermissionException("ingest_agent_run requires enable_external_access");
	}
	const auto &options = input.bind_data->Cast<RunBindData>().options;
	auto metadata = ReadHarborRun(context, options);
	auto dataset_uris = GetTrialDatasetURIs(context, options, metadata);
	InsertRunMetadata(context, metadata, dataset_uris);
	ConvertTrialTrajectories(context, metadata, dataset_uris);
	output.data[0].Append(metadata.job.id);
	output.data[1].Append(Value(metadata.job.name));
	output.data[2].Append(Value::UBIGINT(metadata.trials.size()));
	output.CheckCardinality(1);
	state.done = true;
}

} // namespace

void RegisterRunIngest(ExtensionLoader &loader) {
	DBConfig::GetConfig(loader.GetDatabaseInstance())
	    .AddExtensionOption(Identifier(FAILURE_CLEANUP_SETTING),
	                        "Remove newly written trial datasets if the ingesting transaction rolls back", LogicalType::BOOLEAN,
	                        Value::BOOLEAN(true));
	TableFunction function("ingest_agent_run", {LogicalType::VARCHAR}, IngestRun, BindRun, InitRun);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("format", LogicalType::VARCHAR);
		options.Add("trajectory_destination", LogicalType::VARCHAR);
	});
	loader.RegisterFunction(function);
}

} // namespace duckdb
