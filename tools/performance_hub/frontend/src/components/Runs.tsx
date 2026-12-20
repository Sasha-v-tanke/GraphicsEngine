import { useCallback, useState } from 'react'
import { performanceApi, type RunSummary } from '../api/performance'
import { runHref } from '../routes'
import { useResource } from '../useResource'
import { EmptyState, ErrorState, LoadingState, Notice } from './states'

const outcomeLabels = { measured: 'Измерено', skipped: 'Пропущено', error: 'Ошибка' }
const timeSourceLabels = { cpu: 'время ЦП', real: 'реальное время', manual: 'ручной замер' }

function CursorNavigation({ next, previous, onNext }: {
  next?: string | null
  previous?: () => void
  onNext(cursor: string): void
}) {
  if (!previous && !next) return null
  return <nav className="panel-actions" aria-label="Навигация по страницам результатов">
    <button type="button" disabled={!previous} onClick={previous}>Предыдущая страница</button>
    <button type="button" disabled={!next} onClick={() => { if (next) onNext(next) }}>Следующая страница</button>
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
    {runs.loading && <LoadingState label="Загружаем историю запусков…" />}
    {runs.error && <ErrorState error={runs.error} retry={runs.refresh} />}
    {runs.value && (runs.value.items.length > 0
      ? <div className="table-scroll"><table>
        <caption>Сохранённые запуски</caption>
        <thead><tr><th>ID запуска</th><th>Начало запуска</th><th>Статус</th><th>Коммит</th><th>Версия пресета</th><th>Кейсы</th></tr></thead>
        <tbody>{runs.value.items.map((run) => <tr key={run.run_id}>
          <th scope="row"><a href={runHref(run.run_id)}>{run.run_id}</a></th>
          <td><time dateTime={run.started_at}>{new Date(run.started_at).toLocaleString('ru-RU')}</time></td>
          <td>Завершён</td>
          <td><code title={run.git_commit ?? undefined}>{run.git_commit?.slice(0, 12) ?? 'Недоступно'}</code></td>
          <td>{presetRevision(run)}</td>
          <td>{run.case_count}</td>
        </tr>)}</tbody>
      </table></div>
      : <EmptyState title="Нет сохранённых запусков" detail="Здесь появятся результаты завершённых замеров." />)}
    <CursorNavigation next={runs.value?.next_cursor}
      previous={cursors.length ? () => setCursors((current) => current.slice(0, -1)) : undefined}
      onNext={(next) => setCursors((current) => [...current, next])} />
  </>
}

function presetRevision(run: RunSummary) {
  return run.preset_id ? `${run.preset_id} · версия ${run.revision}` : 'Недоступно'
}

function RunDetails({ id }: { id: string }) {
  const [cursors, setCursors] = useState<string[]>([])
  const cursor = cursors.at(-1) ?? null
  const load = useCallback((signal: AbortSignal) => performanceApi.getRun(id, cursor, signal), [id, cursor])
  const run = useResource(load)
  return <>
    <a href="/runs">Все сохранённые запуски</a>
    {run.loading && <LoadingState label="Загружаем детали запуска…" />}
    {run.error && <ErrorState error={run.error} retry={run.refresh} />}
    {run.value && <section aria-label="Детали запуска">
      <h3>Запуск <code>{run.value.summary.run_id}</code></h3>
      <dl>
        <dt>Статус</dt><dd>Завершён</dd>
        <dt>Начало запуска</dt><dd><time dateTime={run.value.summary.started_at}>{new Date(run.value.summary.started_at).toLocaleString('ru-RU')}</time></dd>
        <dt>Коммит</dt><dd><code>{run.value.summary.git_commit ?? 'Недоступно'}</code></dd>
        <dt>Версия пресета</dt><dd>{presetRevision(run.value.summary)}</dd>
        <dt>Профиль сборки</dt><dd>{run.value.summary.build_profile ?? 'Недоступно'}</dd>
        <dt>Результаты</dt><dd>{run.value.summary.case_count}</dd>
      </dl>
      {run.value.config
        ? <details><summary>Сохранённая конфигурация запуска</summary><pre className="job-log" tabIndex={0}>{JSON.stringify(run.value.config, null, 2)}</pre></details>
        : <Notice>Для этого запуска конфигурация не сохранена.</Notice>}
      <h4>Результаты по кейсам</h4>
      {run.value.cases.map((item) => <section key={item.case_key}>
        <h5>{item.name}</h5>
        <p>{outcomeLabels[item.outcome]} · {timeSourceLabels[item.time_source]}</p>
        {item.metrics.length > 0 && <ul aria-label="Записанные метрики">
          {item.metrics.map((metric) => <li key={metric.metric_id}>
            {metric.metric_id}: {metric.value} {metric.unit} ({metric.kind === 'sample'
              ? `замер ${metric.repetition ?? ''}`.trim() : metric.aggregate_name ?? 'агрегат'})
          </li>)}
        </ul>}
        {item.metrics_truncated && <Notice>В этом обзоре показана часть метрик.</Notice>}
      </section>)}
    </section>}
    <CursorNavigation next={run.value?.next_case_cursor}
      previous={cursors.length ? () => setCursors((current) => current.slice(0, -1)) : undefined}
      onNext={(next) => setCursors((current) => [...current, next])} />
  </>
}
