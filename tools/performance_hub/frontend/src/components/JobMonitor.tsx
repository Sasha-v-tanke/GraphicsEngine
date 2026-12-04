import { useId } from 'react'
import { EmptyState, ErrorState, LoadingState, Notice } from './states'

const jobStatusLabels = {
  queued: 'Queued',
  preparing: 'Preparing',
  building: 'Building',
  running: 'Running',
  importing: 'Importing',
  completed: 'Completed',
  failed: 'Failed',
  cancelled: 'Cancelled',
  interrupted: 'Interrupted',
  unsupported: 'Unsupported',
} as const

export type JobStatus = keyof typeof jobStatusLabels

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

export function JobMonitor({ view }: { view: JobMonitorView }) {
  const headingId = useId()
  return <section className="job-monitor" aria-labelledby={headingId}>
    <h3 id={headingId}>Job Monitor</h3>
    {view.state === 'unavailable' && <Notice>{view.detail}</Notice>}
    {view.state === 'error' && <ErrorState error={view.error} retry={view.retry} />}
    {(view.state === 'ready' || view.state === 'reconnecting') && <JobSnapshot view={view} />}
  </section>
}

function JobSnapshot({ view }: { view: JobSnapshotView }) {
  return <>
    {view.state === 'reconnecting' &&
      <LoadingState label="Reconnecting to job updates. Any jobs shown reflect the last received status." />}
    {view.state === 'ready' && view.jobs.length === 0 &&
      <EmptyState title="No benchmark jobs" detail="Benchmark jobs will appear here." />}
    {view.jobs.length > 0 && <div className="table-scroll">
      <table>
        <thead><tr><th scope="col">Job ID</th><th scope="col">Status</th><th scope="col">Details</th></tr></thead>
        <tbody>{view.jobs.map((job) => <tr key={job.id}>
          <th scope="row"><code>{job.id}</code></th>
          <td>{jobStatusLabels[job.status]}</td>
          <td>{job.detail}</td>
        </tr>)}</tbody>
      </table>
    </div>}
  </>
}
