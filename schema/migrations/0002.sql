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
