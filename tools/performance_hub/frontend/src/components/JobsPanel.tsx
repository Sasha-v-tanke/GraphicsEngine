import { useCallback, useState } from 'react'
import { performanceApi } from '../api/performance'
import { launchedRevision, launchJob } from '../jobLaunches'
import { useJobLogs } from '../useJobLogs'
import { useResource } from '../useResource'
import { JobMonitor } from './JobMonitor'
import { Pagination } from './controls'
import { ErrorState, LoadingState, Notice } from './states'

const pollMs = 5000
const pageSize = 20
const activeStatuses = new Set(['queued', 'preparing', 'building', 'running'])
const retryStatuses = new Set(['failed', 'cancelled', 'interrupted', 'unsupported'])

export function JobsPanel({ jobId, selectJob }: { jobId: string; selectJob(id: string): void }) {
  const [page, setPage] = useState(1)
  const loadJobs = useCallback((signal: AbortSignal) => performanceApi.listJobs((page - 1) * pageSize, signal), [page])
  const jobs = useResource(loadJobs, pollMs)
  const snapshot = jobs.value
  return <section aria-label="Benchmark jobs">
    {jobs.loading && <LoadingState label="Loading jobs…" />}
    {jobs.error && <ErrorState error={jobs.error} retry={jobs.refresh} />}
    {snapshot?.available === false && <JobMonitor view={{ state: 'unavailable', detail: 'Job monitoring requires a configured benchmark runner.' }} />}
    {snapshot?.available && <>
      <JobMonitor view={{ state: 'ready', jobs: snapshot.items }} selectedId={jobId} onSelect={selectJob} />
      {snapshot.total > pageSize &&
        <Pagination page={page} pageCount={Math.ceil(snapshot.total / pageSize)} onPage={setPage} />}
    </>}
    {jobId && snapshot?.available !== false &&
      <SelectedJob key={jobId} jobId={jobId} selectJob={selectJob} refreshJobs={jobs.refresh} />}
  </section>
}

function SelectedJob({ jobId, refreshJobs, selectJob }: {
  jobId: string
  refreshJobs(): void
  selectJob(id: string): void
}) {
  const loadJob = useCallback((signal: AbortSignal) => performanceApi.getJob(jobId, signal), [jobId])
  const { value, loading, error, refresh: refreshJob } = useResource(loadJob, pollMs)
  const refresh = useCallback(() => { refreshJob(); refreshJobs() }, [refreshJob, refreshJobs])
  const [busy, setBusy] = useState(false)
  const [actionError, setActionError] = useState<Error>()
  const status = value?.status
  const lastLaunch = launchedRevision(jobId)

  async function act(action: 'cancel' | 'retry') {
    setBusy(true)
    setActionError(undefined)
    try {
      if (action === 'cancel') {
        await performanceApi.cancelJob(jobId)
      } else if (lastLaunch) {
        const config = await performanceApi.resolvePreset(lastLaunch)
        if (config.build_if_needed) throw new Error('Save a preset with automatic build disabled before starting another job.')
        const newJob = await launchJob(config)
        if (new URLSearchParams(window.location.search).get('job') === jobId) selectJob(newJob.id)
      }
    } catch (reason) {
      setActionError(reason instanceof Error ? reason : new Error(String(reason)))
    } finally {
      setBusy(false)
      refresh()
    }
  }

  return <section className="job-details" aria-label="Selected job">
    <h3>Job <code>{jobId}</code></h3>
    {loading && <LoadingState label="Loading selected job…" />}
    {error && <ErrorState error={error} retry={refresh} />}
    {status && <>
      <p role="status">Job status: {status}</p>
      {activeStatuses.has(status) && <button type="button" disabled={busy || !!error}
        onClick={() => void act('cancel')}>Cancel job</button>}
      {status === 'importing' && <Notice>The job is publishing its Run. Cancellation is unavailable during import.</Notice>}
      {retryStatuses.has(status) && (lastLaunch
        ? <button type="button" disabled={busy || !!error} onClick={() => {
          if (window.confirm('Start a new job using the original saved preset revision?')) void act('retry')
        }}>Retry as new job</button>
        : <Notice>The original preset revision is unavailable in this tab. Select a saved preset to start another job.</Notice>)}
      {status === 'completed' && <Notice>The runner published a Run. The API does not expose the Run ID for this job.</Notice>}
      <SelectedJobLogs jobId={jobId} refresh={refresh} />
    </>}
    {actionError && <ErrorState error={actionError} />}
  </section>
}

function SelectedJobLogs({ jobId, refresh }: { jobId: string; refresh(): void }) {
  const { tail, connection } = useJobLogs(jobId, refresh)
  return <section aria-label="Job logs">
    <h4>Job logs</h4>
    <p role="status">{{
      connecting: 'Connecting to job logs…',
      connected: 'Showing the available log tail.',
      reconnecting: 'Reconnecting to job logs. Any text shown is from the last connection.',
      ended: 'Log stream finished.',
    }[connection]}</p>
    {tail.truncated && <Notice>Some log output was skipped or truncated. The displayed history is incomplete.</Notice>}
    {Object.entries(tail.streams).map(([stream, data]) => data.text && <section key={stream}>
      <h5>{stream}</h5>
      <pre className="job-log" tabIndex={0} aria-label={stream}>{data.text}</pre>
    </section>)}
  </section>
}
