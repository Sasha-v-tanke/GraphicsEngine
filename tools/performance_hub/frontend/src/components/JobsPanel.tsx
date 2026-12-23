import { useCallback, useEffect, useState } from 'react'
import { performanceApi } from '../api/performance'
import { runHref } from '../routes'
import { useJobLogs } from '../useJobLogs'
import { useResource } from '../useResource'
import { jobStatusLabels } from '../jobStatusLabels'
import { JobMonitor } from './JobMonitor'
import { Pagination } from './controls'
import { ErrorState, LoadingState, Notice } from './states'

const pollMs = 5000
const pageSize = 20
const activeStatuses = new Set(['queued', 'preparing', 'building', 'running'])
const retryStatuses = new Set(['failed', 'cancelled', 'interrupted', 'unsupported'])

export function JobsPanel({ jobId, selectJob, onBuildCompleted }: {
  jobId: string
  selectJob(id: string): void
  onBuildCompleted(id: string): void
}) {
  const [page, setPage] = useState(1)
  const loadJobs = useCallback((signal: AbortSignal) => performanceApi.listJobs((page - 1) * pageSize, signal), [page])
  const jobs = useResource(loadJobs, pollMs)
  const snapshot = jobs.value
  return <section aria-label="Задачи бенчмарков">
    {jobs.loading && <LoadingState label="Загружаем задачи…" />}
    {jobs.error && <ErrorState error={jobs.error} retry={jobs.refresh} />}
    {snapshot?.available === false && <JobMonitor view={{ state: 'unavailable', detail: 'Для мониторинга задач настройте runner бенчмарков.' }} />}
    {snapshot?.available && <>
      <JobMonitor view={{ state: 'ready', jobs: snapshot.items.map((job) => ({ ...job, detail: job.kind === 'build' ? `Сборка · ${job.build_profile ?? ''}` : job.failure?.message })) }} selectedId={jobId} onSelect={selectJob} />
      {snapshot.total > pageSize &&
        <Pagination page={page} pageCount={Math.ceil(snapshot.total / pageSize)} onPage={setPage} />}
    </>}
    {jobId && snapshot?.available !== false &&
      <SelectedJob key={jobId} jobId={jobId} selectJob={selectJob} refreshJobs={jobs.refresh} onBuildCompleted={onBuildCompleted} />}
  </section>
}

function SelectedJob({ jobId, refreshJobs, selectJob, onBuildCompleted }: {
  jobId: string
  refreshJobs(): void
  onBuildCompleted(id: string): void
  selectJob(id: string): void
}) {
  const loadJob = useCallback((signal: AbortSignal) => performanceApi.getJob(jobId, signal), [jobId])
  const { value, loading, error, refresh: refreshJob } = useResource(loadJob, pollMs)
  const refresh = useCallback(() => { refreshJob(); refreshJobs() }, [refreshJob, refreshJobs])
  const [busy, setBusy] = useState(false)
  const [actionError, setActionError] = useState<Error>()
  const status = value?.status
  const isBuild = value?.kind === 'build'
  const originalRevision = value?.preset_id && value.revision
    ? { preset_id: value.preset_id, revision: value.revision }
    : undefined
  useEffect(() => {
    if (isBuild && status === 'completed') onBuildCompleted(jobId)
  }, [isBuild, status, jobId, onBuildCompleted])

  async function act(action: 'cancel' | 'retry') {
    setBusy(true)
    setActionError(undefined)
    try {
      if (action === 'cancel') {
        await performanceApi.cancelJob(jobId)
      } else if (isBuild && value?.build_profile) {
        const newJob = await performanceApi.build(value.build_profile)
        if (new URLSearchParams(window.location.search).get('job') === jobId) selectJob(newJob.id)
      } else if (originalRevision) {
        const config = await performanceApi.resolvePreset(originalRevision)
        if (config.build_if_needed) throw new Error('Перед повторным запуском сохраните пресет с отключённой автоматической сборкой.')
        const newJob = await performanceApi.startJob(config)
        if (new URLSearchParams(window.location.search).get('job') === jobId) selectJob(newJob.id)
      }
    } catch (reason) {
      setActionError(reason instanceof Error ? reason : new Error(String(reason)))
    } finally {
      setBusy(false)
      refresh()
    }
  }

  return <section className="job-details" aria-label="Выбранная задача">
    <h3>{isBuild ? 'Задача сборки' : 'Задача'} <code>{jobId}</code></h3>
    {loading && <LoadingState label="Загружаем выбранную задачу…" />}
    {error && <ErrorState error={error} retry={refresh} />}
    {status && <>
      <p role="status">Статус задачи: {jobStatusLabels[status]}</p>
      {activeStatuses.has(status) && <button type="button" disabled={busy || !!error}
        onClick={() => void act('cancel')}>Отменить задачу</button>}
      {status === 'importing' && <Notice>Задача сохраняет результат. При импорте отмена недоступна.</Notice>}
      {retryStatuses.has(status) && (originalRevision || (isBuild && value?.build_profile)
        ? <button type="button" disabled={busy || !!error} onClick={() => {
          if (window.confirm(isBuild ? 'Запустить новую сборку для этого профиля?' : 'Запустить новую задачу с исходной версией пресета?')) void act('retry')
        }}>Запустить заново</button>
        : <Notice>У задачи нет сохранённой версии пресета. Для нового запуска выберите сохранённый пресет.</Notice>)}
      {value?.failure && <p role="alert">{{ configure: 'Конфигурация', build: 'Сборка', execution: 'Запуск', import: 'Импорт' }[value.failure.step]}: {value.failure.message}</p>}
      {status === 'completed' && value?.run_id && <a href={runHref(value.run_id)}>Детали запуска</a>}
      {status === 'completed' && isBuild && <Notice>Сборка завершена. Каталог бенчмарков обновлён.</Notice>}
      <SelectedJobLogs jobId={jobId} refresh={refresh} />
    </>}
    {actionError && <ErrorState error={actionError} />}
  </section>
}

function SelectedJobLogs({ jobId, refresh }: { jobId: string; refresh(): void }) {
  const { tail, connection } = useJobLogs(jobId, refresh)
  return <section aria-label="Журнал задачи">
    <h4>Журнал задачи</h4>
    <p role="status">{{
      connecting: 'Подключаемся к журналу задачи…',
      connected: 'Показаны последние доступные строки журнала.',
      reconnecting: 'Восстанавливаем подключение к журналу. Показаны строки, полученные ранее.',
      ended: 'Передача журнала завершена.',
    }[connection]}</p>
    {tail.truncated && <Notice>Некоторые строки журнала пропущены или обрезаны.</Notice>}
    {Object.entries(tail.streams).map(([stream, data]) => data.text && <section key={stream}>
      <h5>{stream}</h5>
      <pre className="job-log" tabIndex={0} aria-label={stream}>{data.text}</pre>
    </section>)}
  </section>
}
