-- Avoid constructing whole agent_context struct lists ([result.agent_result] /
-- list_transform(result.step_results, s -> s.agent_result)) or checking
-- `result.agent_result IS NOT NULL`, which breaks DuckDB struct projection pushdown
-- and forces full reads of rollout_details / logprobs / metadata / execution_errors.
CREATE OR REPLACE MACRO agent_runs.trial_summaries(relation) AS TABLE
WITH totals AS (
    SELECT *,
        coalesce(
            result.agent_result.n_input_tokens,
            list_sum(list_transform(result.step_results, lambda s: s.agent_result.n_input_tokens)),
            trajectory.n_input_tokens
        ) AS n_input,
        coalesce(
            result.agent_result.n_cache_tokens,
            list_sum(list_transform(result.step_results, lambda s: s.agent_result.n_cache_tokens)),
            trajectory.n_cache_tokens
        ) AS n_cache,
        coalesce(
            result.agent_result.n_output_tokens,
            list_sum(list_transform(result.step_results, lambda s: s.agent_result.n_output_tokens)),
            trajectory.n_output_tokens
        ) AS n_output,
        coalesce(
            result.agent_result.cost_usd,
            list_sum(list_transform(result.step_results, lambda s: s.agent_result.cost_usd)),
            trajectory.cost_usd
        ) AS cost
    FROM query_table(relation)
)
SELECT
    t.trial_id, t.job_id, j.job_name, t.trial_name, t.source_uri,
    CASE WHEN t.config IS NULL OR t.result IS NULL THEN 'partial' ELSE 'complete' END AS metadata_status,
    t.result.task_name AS task_name,
    t.result.source AS source,
    coalesce(agent_runs.trial_agent_name(t.config, t.result), t.trajectory.agent_name) AS agent_name,
    coalesce(t.result.agent_info.model_info.provider, t.trajectory.model_provider) AS model_provider,
    coalesce(t.result.agent_info.model_info.name, t.trajectory.model_name) AS model_name,
    coalesce(t.result.started_at, t.trajectory.started_at) AS started_at,
    coalesce(t.result.finished_at, t.trajectory.finished_at) AS finished_at,
    t.result.verifier_result.rewards AS rewards,
    CASE WHEN isfinite(try_cast(t.result.verifier_result.rewards['reward'] AS DOUBLE))
         THEN try_cast(t.result.verifier_result.rewards['reward'] AS DOUBLE) END AS reward,
    t.result.exception_info.exception_type AS exception_type,
    CASE WHEN t.result IS NULL THEN NULL ELSE t.result.exception_info IS NOT NULL END AS has_error,
    CASE WHEN t.n_input IS NOT NULL
         THEN greatest(0, t.n_input - coalesce(t.n_cache, 0)) END AS input_tokens,
    t.n_cache AS cached_input_tokens,
    t.n_output AS output_tokens,
    t.cost AS cost_usd,
    t.n_input AS total_input_tokens,
    t.dataset_uri
FROM totals AS t
JOIN agent_runs.jobs AS j ON j.job_id = t.job_id;

-- Scope job_summaries trial fallback aggregation to jobs in `relation` that actually
-- need fallback fields, query agent_runs.trials directly (skipping trial_summaries'
-- redundant join to agent_runs.jobs and full struct reads), replace
-- list_sort(list_distinct(list(...))) with list(DISTINCT ... ORDER BY ...), and avoid
-- calling split_model_name twice per agent.
CREATE OR REPLACE MACRO agent_runs.job_summaries(relation) AS TABLE
WITH trial_stats AS (
    SELECT job_id,
        count(*) AS n_trials,
        min(started_at) AS started_at,
        CASE WHEN count(finished_at) = count(*) THEN max(finished_at) END AS finished_at,
        CASE WHEN count(cost_usd) = count(*) THEN sum(cost_usd) END AS cost_usd,
        CASE WHEN count(total_input_tokens) = count(*) THEN sum(total_input_tokens) END AS n_input,
        CASE WHEN count(cached_input_tokens) = count(*) THEN sum(cached_input_tokens) END AS n_cache,
        CASE WHEN count(output_tokens) = count(*) THEN sum(output_tokens) END AS n_output,
        coalesce(list(DISTINCT agent_name ORDER BY agent_name) FILTER (WHERE agent_name IS NOT NULL), []) AS agents,
        coalesce(list(DISTINCT model_provider ORDER BY model_provider) FILTER (WHERE model_provider IS NOT NULL), []) AS providers,
        coalesce(list(DISTINCT model_name ORDER BY model_name) FILTER (WHERE model_name IS NOT NULL), []) AS models
    FROM (
        SELECT job_id,
            coalesce(result.started_at, trajectory.started_at) AS started_at,
            coalesce(result.finished_at, trajectory.finished_at) AS finished_at,
            coalesce(
                result.agent_result.cost_usd,
                list_sum(list_transform(result.step_results, lambda s: s.agent_result.cost_usd)),
                trajectory.cost_usd
            ) AS cost_usd,
            coalesce(
                result.agent_result.n_input_tokens,
                list_sum(list_transform(result.step_results, lambda s: s.agent_result.n_input_tokens)),
                trajectory.n_input_tokens
            ) AS total_input_tokens,
            coalesce(
                result.agent_result.n_cache_tokens,
                list_sum(list_transform(result.step_results, lambda s: s.agent_result.n_cache_tokens)),
                trajectory.n_cache_tokens
            ) AS cached_input_tokens,
            coalesce(
                result.agent_result.n_output_tokens,
                list_sum(list_transform(result.step_results, lambda s: s.agent_result.n_output_tokens)),
                trajectory.n_output_tokens
            ) AS output_tokens,
            coalesce(agent_runs.trial_agent_name(config, result), trajectory.agent_name) AS agent_name,
            coalesce(result.agent_info.model_info.provider, trajectory.model_provider) AS model_provider,
            coalesce(result.agent_info.model_info.name, trajectory.model_name) AS model_name
        FROM agent_runs.trials
        WHERE job_id IN (
            SELECT job_id FROM query_table(relation)
            WHERE config IS NULL
               OR result IS NULL
               OR result.started_at IS NULL
               OR result.finished_at IS NULL
               OR result.n_total_trials IS NULL
               OR result.stats.cost_usd IS NULL
               OR result.stats.n_input_tokens IS NULL
               OR result.stats.n_cache_tokens IS NULL
               OR result.stats.n_output_tokens IS NULL
               OR coalesce(len(list_filter(config.agents, lambda a: a.name IS NOT NULL)), 0) = 0
               OR coalesce(len(list_filter(config.agents, lambda a: a.model_name IS NOT NULL AND strpos(a.model_name, '/') > 0)), 0) = 0
        )
    )
    GROUP BY job_id
)
SELECT
    j.job_id, j.job_name, j.source_uri,
    CASE WHEN j.config IS NULL OR j.result IS NULL THEN 'partial' ELSE 'complete' END AS metadata_status,
    coalesce(j.result.started_at, ts.started_at) AS started_at,
    coalesce(j.result.finished_at, ts.finished_at) AS finished_at,
    coalesce(j.result.n_total_trials, ts.n_trials, 0) AS n_total_trials,
    j.result.stats.n_completed_trials AS n_completed_trials,
    j.result.stats.n_errored_trials AS n_errored_trials,
    coalesce(j.result.stats.cost_usd, ts.cost_usd) AS cost_usd,
    CASE WHEN coalesce(j.result.stats.n_input_tokens, ts.n_input) IS NOT NULL
         THEN greatest(0, coalesce(j.result.stats.n_input_tokens, ts.n_input) - coalesce(coalesce(j.result.stats.n_cache_tokens, ts.n_cache), 0))
    END AS total_input_tokens,
    coalesce(j.result.stats.n_cache_tokens, ts.n_cache) AS total_cached_input_tokens,
    coalesce(j.result.stats.n_output_tokens, ts.n_output) AS total_output_tokens,
    j.config.environment.type AS environment_type,
    coalesce(nullif(list_sort(list_distinct(list_transform(j.config.agents, lambda a: a.name))), []), ts.agents) AS agents,
    coalesce(nullif(list_sort(list_distinct(list_transform(j.split_models, lambda m: m.provider))), []), ts.providers) AS providers,
    coalesce(nullif(list_sort(list_distinct(list_transform(j.split_models, lambda m: m.name))), []), ts.models) AS models,
    list_sort(list_distinct(list_concat(
        list_transform(j.config.datasets, lambda d: CASE WHEN d.path IS NOT NULL
            THEN coalesce(nullif(regexp_extract(rtrim(d.path, '/'), '[^/]+$'), ''), d.path)
            ELSE d.name END),
        list_transform(j.config.tasks, lambda t: coalesce(t.name,
            nullif(regexp_extract(rtrim(t.path, '/'), '[^/]+$'), ''), t.path))
    ))) AS datasets
FROM (
    SELECT *,
        list_transform(config.agents, lambda a: agent_runs.split_model_name(a.model_name)) AS split_models
    FROM query_table(relation)
) AS j
LEFT JOIN trial_stats ts ON ts.job_id = j.job_id;
