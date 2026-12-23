import { useId } from 'react'
import type { JobStatus } from '../api/performance'
import { jobStatusLabels } from '../jobStatusLabels'
import { EmptyState, ErrorState, LoadingState, Notice } from './states'

export type JobSummary = {
  id: string
  status: JobStatus
  detail?: string
}

type JobSnapshotView = {
  state: 'ready' | 'reconnecting'
  jobs: readonly JobSummary[]
}

export type JobMonitorView =
  | JobSnapshotView
  | { state: 'unavailable'; detail: string }
  | { state: 'error'; error: Error; retry?: () => void }

export function JobMonitor({ view, selectedId, onSelect }: {
  view: JobMonitorView
  selectedId?: string
  onSelect?(id: string): void
}) {
  const headingId = useId()
  return <section className="job-monitor" aria-labelledby={headingId}>
    <h3 id={headingId}>Монитор задач</h3>
    {view.state === 'unavailable' && <Notice>{view.detail}</Notice>}
    {view.state === 'error' && <ErrorState error={view.error} retry={view.retry} />}
    {(view.state === 'ready' || view.state === 'reconnecting') && <JobSnapshot view={view} selectedId={selectedId} onSelect={onSelect} />}
  </section>
}

function JobSnapshot({ view, selectedId, onSelect }: {
  view: JobSnapshotView
  selectedId?: string
  onSelect?(id: string): void
}) {
  return <>
    {view.state === 'reconnecting' &&
      <LoadingState label="Восстанавливаем соединение. Показаны последние полученные статусы задач." />}
    {view.state === 'ready' && view.jobs.length === 0 &&
      <EmptyState title="Нет задач" detail="Здесь появятся задачи по сборке и запуску бенчмарков." />}
    {view.jobs.length > 0 && <div className="table-scroll">
      <table>
        <thead><tr><th scope="col">ID задачи</th><th scope="col">Статус</th><th scope="col">Подробности</th></tr></thead>
        <tbody>{view.jobs.map((job) => <tr key={job.id}>
          <th scope="row">{onSelect
            ? <a href={`/benchmarks?job=${encodeURIComponent(job.id)}`} aria-current={selectedId === job.id ? 'true' : undefined}
              onClick={(event) => {
                if (event.ctrlKey || event.metaKey || event.shiftKey || event.altKey) return
                event.preventDefault()
                onSelect(job.id)
              }}><code>{job.id}</code></a>
            : <code>{job.id}</code>}</th>
          <td>{jobStatusLabels[job.status]}</td>
          <td>{job.detail}</td>
        </tr>)}</tbody>
      </table>
    </div>}
  </>
}
