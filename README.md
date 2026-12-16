# agent_runs

Turn a Harbor job directory into job/trial metadata in a queryable DuckDB file
and one Lance dataset per trial with a single `ingest_agent_run` call. The job
and trial records live in `agent_runs.jobs` and `agent_runs.trials`; each
trial's trajectory goes to the storage location you choose. You can filter and
join runs in SQL, then follow a trial's `dataset_uri` to its trajectory without
manually parsing job directories or copying media into the database.

`ingest_agent_run` and `read_atif` share the
[Open Arrow Access](https://github.com/dentiny/open-arrow-access) ATIF reader
through `duckdb_lance_conversion`. It decodes trajectories and embeds images
and audio. DuckDB manages filesystem credentials and Harbor metadata, and
the Lance writer stores the media as Blob V2.

## Ingest a Harbor job

Job and trial `config.json` and `result.json` files are optional. Ingestion
recursively discovers `trajectory.json`, including directly inside a trial,
under `agent/`, and in nested phase directories. A complete Harbor directory
can look like this:

```text
my-job/
├── config.json
├── result.json
└── task__abc/
    ├── config.json
    ├── result.json
    └── agent/
        ├── trajectory.json
        ├── atif-image.png
        └── atif-audio.wav
```

Media files are needed only when the trajectory references them. ATIF media
paths resolve relative to `trajectory.json`. For remote media in a local trajectory,
load the matching DuckDB filesystem extension (e.g. `httpfs` for S3, GCS or
HTTP(S), `azure` for Azure) and configure secrets scoped to the media URLs.
Remote trajectories can reference media on
the same origin or inline data. Ingestion embeds the bytes in Lance and keeps
the original references in `raw_json`.

Open a file-backed DuckDB database if you want to keep the metadata between
sessions. Loading the extension creates or updates its tables in that database.

```sh
duckdb agent_runs.duckdb
```

```sql
FORCE INSTALL agent_runs FROM community;
LOAD agent_runs;

CALL ingest_agent_run(
    '/data/jobs/my-job',
    trajectory_destination := '/data/datasets/my-job'
);
```

The call returns `job_id`, `job_name`, and `trials_ingested`. It writes each
trial's Lance dataset to `<trajectory_destination>/<trial UUID>.lance` and saves that URI in
`agent_runs.trials.dataset_uri`. A local destination is stored as an absolute, normalized
path, so the URI does not depend on the working directory. Conversion of different trials runs in
parallel. You can query the persisted metadata immediately:

```sql
SELECT job_id, job_name FROM agent_runs.jobs;
SELECT trial_id, trial_name, dataset_uri FROM agent_runs.trials;
SELECT job_name, config.n_attempts, result.stats.n_completed_trials
FROM agent_runs.jobs;
```

Known metadata fields remain typed, including nested fields like those in
the last query.
Use a Lance reader to query the datasets at those URIs; `agent_runs` writes
Lance datasets but does not provide a Lance dataset reader.

`trajectory_destination` is required when the job has trials; a job without
trials can omit it. `format := 'harbor'` is optional and is the only supported
format today. Job and trial UUIDs come from Harbor result files when present.
Otherwise, stable UUIDv5 identifiers use the canonical source URI; `source_uri`
preserves that provenance. Missing names fall back to the directory name
(job) or relative directory path (trial). Missing config/results remain SQL
NULL, and summary macros report `metadata_status = 'partial'` with unknown
statistics left NULL. Malformed supplied metadata still fails ingestion. Existing rows are not replaced, so importing the same
job again fails on its unique ID. The extension reads metadata and trajectories;
it does not copy other job files, logs, or artifacts.

## Schema management

`LOAD agent_runs` creates the fixed `agent_runs` schema and its jobs/trials tables
in the default DuckDB database on first load. On later loads, it compares the
recorded version with the available numbered SQL migrations and applies only
newer versions. The version and the SQL that was applied are stored in
`agent_runs.schema_migrations`:

```sql
SELECT version FROM agent_runs.schema_migrations ORDER BY version;
```

To target an `ATTACH`ed database instead of the startup default catalog, select it
with `USE` and run `migrate_agent_runs_schema()` (or pass `catalog := '<name>'`):

```sql
ATTACH 'agent_runs.duckdb' AS objdb;
USE objdb;
CALL migrate_agent_runs_schema();
```

`ingest_agent_run` writes to the session's active catalog (`USE <catalog>`),
falling back to the default database when no `USE` has been executed.

The tables and migration history persist together in a file-backed DuckDB
database; Lance datasets remain at their external destinations. Migration SQL
is bundled in the extension binary, so `INSTALL` and `LOAD` need no companion
files. A failed migration rolls back as a unit.
See [schema design and evolution](schema/README.md) for the table layout and
migration policy. This pre-release change updates `0001.sql` directly; use a
fresh database for the nullable metadata layout. It does not upgrade catalogs
created with the previous baseline.

## Storage and failures

For S3 sources or destinations, configure the appropriate DuckDB secret and
load `httpfs` when required. A Harbor job source may be a local directory or
an S3 prefix. The Lance datasets live outside the DuckDB database file.

Trial datasets follow the transaction that inserted their metadata. If that
transaction rolls back, the extension removes the files under this call's dataset
destinations, even if no valid Lance dataset was committed. This applies when a
trial conversion fails, when `COMMIT` fails (for example, on a conflicting
concurrent ingestion), and on an explicit `ROLLBACK`. Started conversions stop
before the cleanup runs. With cleanup enabled, ingestion refuses to start when a
destination already contains files, so cleanup cannot remove a preexisting
dataset. A deletion error is returned to the caller; datasets not yet deleted
may remain.

If the destination credentials lack delete permission, disable cleanup before
ingestion:

```sql
SET agent_runs_failure_cleanup = false;
```

With cleanup disabled, a failed call or rolled-back transaction can leave
partial or orphaned datasets.
