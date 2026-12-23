import { useCallback, useState } from 'react'
import { performanceApi, type RunSummary } from '../api/performance'
import { runHref } from '../routes'
import { useResource } from '../useResource'
import { EmptyState, ErrorState, LoadingState, Notice } from './states'

function CursorNavigation({ next, previous, onNext }: {
  next?: string | null
  previous?: () => void
  onNext(cursor: string): void
}) {
  if (!previous && !next) return null
  return <nav className="panel-actions" aria-label="Results pagination">
    <button type="button" disabled={!previous} onClick={previous}>Previous page</button>
    <button type="button" disabled={!next} onClick={() => { if (next) onNext(next) }}>Next page</button>
  </nav>
}

export function Runs({ id }: { id: string }) {
  return id ? <RunDetails key={id} id={id} /> : <RunList />
}

function RunList() {
  const [cursors, setCursors] = useState<string[]>([])
  const cursor = cursors.at(-1) ?? null
  const load = useCallback((signal: AbortSignal) => performanceApi.listRuns(cursor, signal), [cursor])
  const runs = useResource(load)
  return <>
    {runs.loading && <LoadingState label="Loading saved Runs…" />}
    {runs.error && <ErrorState error={runs.error} retry={runs.refresh} />}
    {runs.value && (runs.value.items.length > 0
      ? <div className="table-scroll"><table>
        <caption>Saved Runs</caption>
        <thead><tr><th>Run ID</th><th>Started</th><th>Status</th><th>Commit</th><th>Preset revision</th><th>Cases</th></tr></thead>
        <tbody>{runs.value.items.map((run) => <tr key={run.run_id}>
          <th scope="row"><a href={runHref(run.run_id)}>{run.run_id}</a></th>
          <td><time dateTime={run.started_at}>{new Date(run.started_at).toLocaleString()}</time></td>
          <td>{run.status}</td>
          <td><code title={run.git_commit ?? undefined}>{run.git_commit?.slice(0, 12) ?? 'Unavailable'}</code></td>
          <td>{presetRevision(run)}</td>
          <td>{run.case_count}</td>
        </tr>)}</tbody>
      </table></div>
      : <EmptyState title="No saved Runs" detail="Completed benchmark runs will appear here." />)}
    <CursorNavigation next={runs.value?.next_cursor}
      previous={cursors.length ? () => setCursors((current) => current.slice(0, -1)) : undefined}
      onNext={(next) => setCursors((current) => [...current, next])} />
  </>
}

function presetRevision(run: RunSummary) {
  return run.preset_id ? `${run.preset_id} · revision ${run.revision}` : 'Unavailable'
}

function RunDetails({ id }: { id: string }) {
  const [cursors, setCursors] = useState<string[]>([])
  const cursor = cursors.at(-1) ?? null
  const load = useCallback((signal: AbortSignal) => performanceApi.getRun(id, cursor, signal), [id, cursor])
  const run = useResource(load)
  return <>
    <a href="/runs">All saved Runs</a>
    {run.loading && <LoadingState label="Loading Run details…" />}
    {run.error && <ErrorState error={run.error} retry={run.refresh} />}
    {run.value && <section aria-label="Run details">
      <h3>Run <code>{run.value.summary.run_id}</code></h3>
      <dl>
        <dt>Status</dt><dd>{run.value.summary.status}</dd>
        <dt>Started</dt><dd><time dateTime={run.value.summary.started_at}>{new Date(run.value.summary.started_at).toLocaleString()}</time></dd>
        <dt>Commit</dt><dd><code>{run.value.summary.git_commit ?? 'Unavailable'}</code></dd>
        <dt>Preset revision</dt><dd>{presetRevision(run.value.summary)}</dd>
        <dt>Build profile</dt><dd>{run.value.summary.build_profile ?? 'Unavailable'}</dd>
        <dt>Results</dt><dd>{run.value.summary.case_count}</dd>
      </dl>
      {run.value.config
        ? <details><summary>Saved RunConfig</summary><pre className="job-log" tabIndex={0}>{JSON.stringify(run.value.config, null, 2)}</pre></details>
        : <Notice>This Run has no saved runner configuration.</Notice>}
      <h4>Case results</h4>
      {run.value.cases.map((item) => <section key={item.case_key}>
        <h5>{item.name}</h5>
        <p>{item.outcome} · {item.time_source} time</p>
        {item.metrics.length > 0 && <ul aria-label="Recorded metrics">
          {item.metrics.map((metric) => <li key={metric.metric_id}>
            {metric.metric_id}: {metric.value} {metric.unit} ({metric.kind === 'sample'
              ? `sample ${metric.repetition ?? ''}`.trim() : metric.aggregate_name ?? 'aggregate'})
          </li>)}
        </ul>}
        {item.metrics_truncated && <Notice>Additional metrics were omitted from this overview.</Notice>}
      </section>)}
    </section>}
    <CursorNavigation next={run.value?.next_case_cursor}
      previous={cursors.length ? () => setCursors((current) => current.slice(0, -1)) : undefined}
      onNext={(next) => setCursors((current) => [...current, next])} />
  </>
}
