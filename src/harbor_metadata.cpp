#include "duckdb/common/file_system.hpp"
#include "duckdb/common/path.hpp"
#include "duckdb/common/set.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "schema_migration.hpp"
#include "mbedtls_wrapper.hpp"
#include "run_ingest.hpp"

#include <atomic>
#include <string_view>
#include <utility>

namespace duckdb {
namespace {

idx_t WorkerCount(DatabaseInstance &db, idx_t item_count) {
	return MaxValue<idx_t>(1, MinValue<idx_t>(item_count, MaxValue<idx_t>(1, db.NumberOfThreads())));
}

Value ReadMetadataDocument(ClientContext &context, FileSystem &fs, const string &path) {
	auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_NULL_IF_NOT_EXISTS);
	if (!file) {
		return Value(LogicalType::VARIANT());
	}
	auto size = file->GetFileSize();
	if (size < 0) {
		throw IOException("Cannot determine metadata file size: %s", path);
	}
	string contents(idx_t(size), '\0');
	file->Read(contents.data(), idx_t(size), 0);
	// JSON-to-VARIANT is the only parse, and it yields NULL rather than an error for malformed input.
	auto document = Value(std::move(contents)).WithType(LogicalType::JSON()).CastAs(context, LogicalType::VARIANT());
	if (document.IsNull()) {
		throw InvalidInputException("Malformed JSON document: %s", path);
	}
	return document;
}

Value ReadField(ClientContext &context, const Value &document, std::string_view name) {
	if (document.IsNull()) {
		return Value(LogicalType::VARCHAR);
	}
	auto projected = document.CastAs(context, LogicalType::STRUCT({{Identifier(name), LogicalType::VARCHAR}}));
	return StructValue::GetChildren(projected)[0];
}

//! Same URL-namespace UUIDv5 rule as the catalog service; generated IDs are not producer IDs.
Value CatalogID(const string &kind, const string &source) {
	static const unsigned char url_namespace[] = {0x6b, 0xa7, 0xb8, 0x11, 0x9d, 0xad, 0x11, 0xd1,
	                                              0x80, 0xb4, 0x00, 0xc0, 0x4f, 0xd4, 0x30, 0xc8};
	duckdb_mbedtls::MbedTlsWrapper::SHA1State sha;
	sha.AddString(string(reinterpret_cast<const char *>(url_namespace), sizeof(url_namespace)));
	sha.AddString(StringUtil::Format("harbor-catalog:%s:%s", kind, source));
	auto hash = sha.Finalize();
	hash[6] = char((static_cast<unsigned char>(hash[6]) & 0x0f) | 0x50);
	hash[8] = char((static_cast<unsigned char>(hash[8]) & 0x3f) | 0x80);
	return Value::UUID(UUID::FromBlob(const_data_ptr_cast(hash.data())));
}

string Provenance(FileSystem &fs, const string &path) {
	if (FileSystem::IsRemoteFile(path)) {
		return path;
	}
	auto canonical = StringUtil::Replace(fs.CanonicalizePath(path), fs.PathSeparator(path), "/");
	return StringUtil::Format("file://%s", StringUtil::URLEncode(canonical, false));
}

RunRecord ReadMetadataRecord(ClientContext &context, FileSystem &fs, const string &directory, const string &source_uri,
                             const string &kind) {
	RunRecord record;
	record.source_uri = source_uri;
	record.config = ReadMetadataDocument(context, fs, fs.JoinPath(directory, "config.json"));
	record.result = ReadMetadataDocument(context, fs, fs.JoinPath(directory, "result.json"));
	auto id = ReadField(context, record.result, "id");
	record.id = id.IsNull() ? CatalogID(kind, source_uri) : id.CastAs(context, LogicalType::UUID);
	return record;
}

struct TrialResultFields {
	Value id;
	Value trial_name;
};

TrialResultFields ReadTrialResultFields(ClientContext &context, const Value &document) {
	if (document.IsNull()) {
		return {Value(LogicalType::VARCHAR), Value(LogicalType::VARCHAR)};
	}
	auto projected = document.CastAs(
	    context, LogicalType::STRUCT({{Identifier("id"), LogicalType::VARCHAR},
	                                  {Identifier("trial_name"), LogicalType::VARCHAR}}));
	const auto &children = StructValue::GetChildren(projected);
	return {children[0], children[1]};
}

//! Run one Glob pattern on its own connection so S3 directory listings run concurrently.
class GlobTask : public BaseExecutorTask {
public:
	GlobTask(TaskExecutor &executor, DatabaseInstance &db, const ClientConfig &config, string pattern,
	         vector<string> &output)
	    : BaseExecutorTask(executor), db(db), config(config), pattern(std::move(pattern)), output(output) {
	}

	void ExecuteTask() override {
		Connection connection(db);
		connection.context->config = config;
		auto &fs = FileSystem::GetFileSystem(*connection.context);
		for (const auto &entry : fs.Glob(pattern)) {
			output.push_back(entry.path);
		}
	}

	string TaskType() const override {
		return "GlobTask";
	}

private:
	DatabaseInstance &db;
	const ClientConfig &config;
	string pattern;
	vector<string> &output;
};

vector<string> FindTrajectories(ClientContext &context, FileSystem &fs, const string &source) {
	vector<string> patterns = {
	    fs.JoinPath(source, "**", "trajectory.json"),
	    fs.JoinPath(source, "*", "config.json"),
	    fs.JoinPath(source, "trials", "*", "config.json"),
	};
	vector<vector<string>> matches(patterns.size());
	TaskExecutor executor(context);
	vector<unique_ptr<BaseExecutorTask>> tasks;
	tasks.reserve(patterns.size());
	for (idx_t i = 0; i < patterns.size(); i++) {
		tasks.emplace_back(
		    make_uniq<GlobTask>(executor, *context.db, context.config, std::move(patterns[i]), matches[i]));
	}
	executor.ScheduleTasks(std::move(tasks));
	executor.WorkOnTasks();

	set<string> paths(matches[0].begin(), matches[0].end());
	// Metadata-only trials still surface missing trajectories as conversion errors.
	for (idx_t pattern_idx = 1; pattern_idx < matches.size(); pattern_idx++) {
		for (const auto &path : matches[pattern_idx]) {
			auto directory = Path::FromString(path).Parent().ToString();
			if (Path::FromString(directory).GetPathSegments().back() == "trials") {
				continue;
			}
			auto root = fs.JoinPath(directory, "trajectory.json");
			auto agent = fs.JoinPath(directory, "agent", "trajectory.json");
			if (!paths.count(root) && !paths.count(agent)) {
				paths.insert(agent);
			}
		}
	}
	return vector<string>(paths.begin(), paths.end());
}

struct TrialWorkItem {
	string directory;
	string relative;
	string trajectory_path;
};

//! Reuse one connection and prepared statement per worker across trials via work stealing.
class ReadTrialsWorkerTask : public BaseExecutorTask {
public:
	ReadTrialsWorkerTask(TaskExecutor &executor, DatabaseInstance &db, const ClientConfig &config, Identifier catalog,
	                     const string &summary_sql, const vector<TrialWorkItem> &items, vector<RunRecord> &trials,
	                     std::atomic<idx_t> &next_index, std::atomic<bool> &failed)
	    : BaseExecutorTask(executor), db(db), config(config), catalog(std::move(catalog)), summary_sql(summary_sql),
	      items(items), trials(trials), next_index(next_index), failed(failed) {
	}

	void ExecuteTask() override {
		Connection connection(db);
		connection.context->config = config;
		if (!catalog.empty()) {
			auto use_result = connection.Query(StringUtil::Format("USE %s", SQLIdentifier::ToString(catalog)));
			use_result->ThrowIfError();
		}
		auto summary_stmt = connection.Prepare(summary_sql);
		if (summary_stmt->HasError()) {
			summary_stmt->error.Throw();
		}
		auto &context = *connection.context;
		auto &fs = FileSystem::GetFileSystem(context);
		try {
			while (!failed.load(std::memory_order_relaxed)) {
				auto index = next_index.fetch_add(1, std::memory_order_relaxed);
				if (index >= items.size()) {
					break;
				}
				const auto &item = items[index];
				RunRecord record;
				record.source_uri = Provenance(fs, item.trajectory_path);
				record.config = ReadMetadataDocument(context, fs, fs.JoinPath(item.directory, "config.json"));
				record.result = ReadMetadataDocument(context, fs, fs.JoinPath(item.directory, "result.json"));
				auto fields = ReadTrialResultFields(context, record.result);
				record.id = fields.id.IsNull() ? CatalogID("trial", record.source_uri)
				                               : fields.id.CastAs(context, LogicalType::UUID);
				record.name = fields.trial_name.IsNull() ? item.relative : StringValue::Get(fields.trial_name);
				record.trajectory_path = item.trajectory_path;
				auto document = ReadMetadataDocument(context, fs, item.trajectory_path);
				if (!document.IsNull()) {
					auto summary = summary_stmt->Execute(document);
					summary->ThrowIfError();
					record.trajectory = summary->Fetch()->GetValue(0, 0);
				}
				trials[index] = std::move(record);
			}
		} catch (...) {
			failed.store(true, std::memory_order_relaxed);
			throw;
		}
	}

	string TaskType() const override {
		return "ReadTrialsWorkerTask";
	}

private:
	DatabaseInstance &db;
	const ClientConfig &config;
	Identifier catalog;
	const string &summary_sql;
	const vector<TrialWorkItem> &items;
	vector<RunRecord> &trials;
	std::atomic<idx_t> &next_index;
	std::atomic<bool> &failed;
};

} // namespace

RunMetadata ReadHarborRun(ClientContext &context, const RunOptions &options) {
	auto &fs = FileSystem::GetFileSystem(context);
	if (options.source.empty()) {
		throw InvalidInputException("job_directory must not be empty");
	}
	// Glob returns expanded, normalized paths; trial names are suffixes of this root.
	auto source = fs.CanonicalizePath(options.source);
	StringUtil::RTrim(source, "/");
	if (source.empty()) {
		throw InvalidInputException("job_directory must not be the root directory");
	}
	RunMetadata metadata;
	metadata.job = ReadMetadataRecord(context, fs, source, Provenance(fs, source), "job");
	auto name = ReadField(context, metadata.job.config, "job_name");
	metadata.job.name = name.IsNull() ? Path::FromString(source).GetPathSegments().back() : StringValue::Get(name);
	auto trajectories = FindTrajectories(context, fs, source);
	if (trajectories.empty() && metadata.job.config.IsNull() && metadata.job.result.IsNull()) {
		throw InvalidInputException("No trajectories or Job metadata found: %s", source);
	}
	if (!trajectories.empty() && options.trajectory_destination.empty()) {
		throw InvalidInputException("trajectory_destination is required to populate trials.dataset_uri");
	}
	if (trajectories.empty()) {
		return metadata;
	}
	const auto target_catalog = DatabaseManager::GetDefaultDatabase(context);
	const auto summary_sql =
	    StringUtil::Format("SELECT %s(?::VARIANT)", GetAgentRunsName(context, "atif_metadata").ToString());
	vector<TrialWorkItem> items;
	items.reserve(trajectories.size());
	for (idx_t i = 0; i < trajectories.size(); i++) {
		auto directory = Path::FromString(trajectories[i]).Parent();
		if (directory.GetPathSegments().back() == "agent") {
			directory = directory.Parent();
		}
		auto directory_path = directory.ToString();
		if (directory_path.size() <= source.size()) {
			throw InvalidInputException("trajectory.json must be inside a Trial directory: %s", trajectories[i]);
		}
		auto relative = directory_path.substr(source.size() + 1);
		items.push_back({std::move(directory_path), std::move(relative), std::move(trajectories[i])});
	}
	metadata.trials.resize(items.size());
	const auto workers = WorkerCount(*context.db, items.size());
	std::atomic<idx_t> next_index {0};
	std::atomic<bool> failed {false};
	TaskExecutor executor(context);
	vector<unique_ptr<BaseExecutorTask>> tasks;
	tasks.reserve(workers);
	for (idx_t w = 0; w < workers; w++) {
		tasks.emplace_back(make_uniq<ReadTrialsWorkerTask>(executor, *context.db, context.config, target_catalog,
		                                                   summary_sql, items, metadata.trials, next_index, failed));
	}
	executor.ScheduleTasks(std::move(tasks));
	executor.WorkOnTasks();
	return metadata;
}

} // namespace duckdb
