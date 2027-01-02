
import { useCallback, useEffect, useMemo, useRef, useState, type Dispatch, type SetStateAction } from 'react'
import { performanceApi, type RunHistoryDetail, type RunHistoryFilters, type RunHistoryStatus, type RunHistorySummary } from '../api/performance'
import { compareHref, getSelectedRunIds, isRunId } from '../routes'
import { useResource } from '../useResource'
import { EmptyState, ErrorState, LoadingState, Notice } from './states'

const statusLabels: Record<RunHistoryStatus, string> = {
  completed: 'Завершён', failed: 'Ошибка', interrupted: 'Прерван', cancelled: 'Отменён',
}
const outcomeLabels = { measured: 'Измерено', skipped: 'Пропущено', error: 'Ошибка' } as const
type FilterDraft = {
  from: string; to: string; status: string; preset_id: string; git_branch: string
  git_revision: string; machine_name: string; build_profile: string; source: string
  case_name: string; case_source: 'cpu' | 'real' | 'manual'
}
const MIN_PYTHON_DATETIME_MICROSECONDS = -62_135_596_800_000_000n
const MAX_PYTHON_DATETIME_MICROSECONDS = 253_402_300_799_999_999n
const emptyDraft: FilterDraft = {
  from: '', to: '', status: '', preset_id: '', git_branch: '', git_revision: '',
  machine_name: '', build_profile: '', source: '', case_name: '', case_source: 'cpu',
}
type ParsedRunFilters = { filters: RunHistoryFilters; invalid: boolean }
type CaseFilterSource = FilterDraft['case_source']

function isRecord(value: unknown): value is Record<string, unknown> {
  return value !== null && typeof value === 'object' && !Array.isArray(value)
}

function isBoundedString(value: unknown): value is string {
  return typeof value === 'string' && value.length > 0 && Array.from(value).length <= 256
}

function dateFilterMicroseconds(value: unknown): bigint | null {
  if (typeof value !== 'string') return null
  const match = /^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2}):(\d{2})(?:\.(\d+))?(Z|[+-]\d{2}:?\d{2})$/.exec(value)
  if (!match) return null

  const year = Number(match[1])
  const month = Number(match[2])
  const day = Number(match[3])
  const hour = Number(match[4])
  const minute = Number(match[5])
  const second = Number(match[6])
  if (year < 1 || month < 1 || month > 12 || hour > 23 || minute > 59 || second > 59) return null

  const isLeapYear = year % 4 === 0 && (year % 100 !== 0 || year % 400 === 0)
  const daysInMonth = [31, isLeapYear ? 29 : 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31]
  if (day < 1 || day > daysInMonth[month - 1]) return null

  const zone = match[8]
  let offsetMinutes = 0
  if (zone !== 'Z') {
    const offsetHours = Number(zone.slice(1, 3))
    const offsetRemainder = Number(zone.slice(-2))
    if (offsetHours > 23 || offsetRemainder > 59) return null
    const direction = zone[0] === '+' ? 1 : -1
    offsetMinutes = direction * (offsetHours * 60 + offsetRemainder)
  }

  const date = new Date(0)
  date.setUTCFullYear(year, month - 1, day)
  date.setUTCHours(hour, minute, second, 0)
  const milliseconds = date.getTime()
  if (!Number.isFinite(milliseconds)) return null

  // datetime.fromisoformat truncates fractional seconds to backend microsecond precision.
  const fraction = (match[7] ?? '').slice(0, 6).padEnd(6, '0')
  const microseconds = Number(fraction || '0')
  const utcMicroseconds = (
    BigInt(milliseconds) * 1000n
    + BigInt(microseconds)
    - BigInt(offsetMinutes) * 60_000_000n
  )
  if (
    utcMicroseconds < MIN_PYTHON_DATETIME_MICROSECONDS
    || utcMicroseconds > MAX_PYTHON_DATETIME_MICROSECONDS
  ) return null
  return utcMicroseconds
}

function isDateFilter(value: unknown): value is string {
  return dateFilterMicroseconds(value) !== null
}

function parseCaseFilter(value: string): [string, CaseFilterSource] | null {
  try {
    const pair: unknown = JSON.parse(value)
    if (!Array.isArray(pair) || pair.length !== 2 || typeof pair[0] !== 'string'
      || (pair[1] !== 'cpu' && pair[1] !== 'real' && pair[1] !== 'manual')
      || new TextEncoder().encode(value).length > 1024 || JSON.stringify(pair) !== value) return null
    return [pair[0], pair[1]]
  } catch {
    return null
  }
}

function readFilters(search: string): ParsedRunFilters {
  const invalid = (): ParsedRunFilters => ({ filters: {}, invalid: true })
  let value: unknown
  try {
    value = JSON.parse(new URLSearchParams(search).get('filters') ?? '{}')
  } catch {
    return invalid()
  }
  if (!isRecord(value)) return invalid()

  const allowedKeys = new Set([
    'started_at', 'source', 'status', 'preset_id', 'preset_revision', 'case',
    'git_branch', 'git_revision', 'git_dirty', 'build_profile', 'machine_name',
  ])
  if (Object.keys(value).some((key) => !allowedKeys.has(key))) return invalid()

  const filters: RunHistoryFilters = {}
  if ('started_at' in value) {
    const range = value.started_at
    if (!isRecord(range) || Object.keys(range).some((key) => key !== 'from' && key !== 'to')
      || (!('from' in range) && !('to' in range))
      || ('from' in range && !isDateFilter(range.from))
      || ('to' in range && !isDateFilter(range.to))) return invalid()
    const from = 'from' in range ? range.from as string : undefined
    const to = 'to' in range ? range.to as string : undefined
    const fromInstant = from === undefined ? null : dateFilterMicroseconds(from)
    const toInstant = to === undefined ? null : dateFilterMicroseconds(to)
    if (fromInstant !== null && toInstant !== null && fromInstant > toInstant) return invalid()
    filters.started_at = {
      ...(from ? { from } : {}),
      ...(to ? { to } : {}),
    }
  }
  if ('source' in value) {
    if (!isBoundedString(value.source)) return invalid()
    filters.source = value.source
  }
  if ('status' in value) {
    if (value.status !== 'completed' && value.status !== 'failed'
      && value.status !== 'interrupted' && value.status !== 'cancelled') return invalid()
    filters.status = value.status
  }
  if ('preset_id' in value) {
    if (!isBoundedString(value.preset_id) || !isRunId(value.preset_id)) return invalid()
    filters.preset_id = value.preset_id
  }
  if ('preset_revision' in value) {
    if (typeof value.preset_revision !== 'number' || !Number.isSafeInteger(value.preset_revision)
      || value.preset_revision < 1 || !filters.preset_id) return invalid()
    filters.preset_revision = value.preset_revision
  }
  if ('case' in value) {
    if (typeof value.case !== 'string' || !parseCaseFilter(value.case)) return invalid()
    filters.case = value.case
  }
  for (const key of ['git_branch', 'git_revision', 'build_profile', 'machine_name'] as const) {
    if (key in value) {
      const fieldValue = value[key]
      if (!isBoundedString(fieldValue)) return invalid()
      filters[key] = fieldValue
    }
  }
  if ('git_dirty' in value) {
    if (value.git_dirty !== null && typeof value.git_dirty !== 'boolean') return invalid()
    filters.git_dirty = value.git_dirty
  }
  return { filters, invalid: false }
}

function draftFromSearch(search: string): FilterDraft {
  const filters = readFilters(search).filters
  const caseFilter = filters.case ? parseCaseFilter(filters.case) : null
  return {
    ...emptyDraft,
    from: filters.started_at?.from?.slice(0, 10) ?? '',
    to: filters.started_at?.to?.slice(0, 10) ?? '',
    status: filters.status ?? '',
    preset_id: filters.preset_id ?? '',
    git_branch: filters.git_branch ?? '',
    git_revision: filters.git_revision ?? '',
    machine_name: filters.machine_name ?? '',
    build_profile: filters.build_profile ?? '',
    source: filters.source ?? '',
    case_name: caseFilter?.[0] ?? '',
    case_source: caseFilter?.[1] ?? 'cpu',
  }
}
function filtersFromDraft(draft: FilterDraft): RunHistoryFilters {
  const filters: RunHistoryFilters = {}
  if (draft.from || draft.to) filters.started_at = {
    ...(draft.from ? { from: draft.from + 'T00:00:00.000000Z' } : {}),
    ...(draft.to ? { to: draft.to + 'T23:59:59.999999Z' } : {}),
  }
  if (draft.status) filters.status = draft.status as RunHistoryStatus
  for (const key of ['preset_id', 'git_branch', 'git_revision', 'machine_name', 'build_profile', 'source'] as const) {
    const value = draft[key].trim()
    if (value) filters[key] = value
  }
  if (draft.case_name.trim()) filters.case = JSON.stringify([draft.case_name.trim(), draft.case_source])
  return filters
}
function pushRunsUrl(params: URLSearchParams) {
  window.history.pushState({}, '', '/runs' + (params.size ? '?' + params : ''))
  window.dispatchEvent(new PopStateEvent('popstate'))
}
function listHref(search: string) {
  const params = new URLSearchParams(search); params.delete('run')
  return '/runs' + (params.size ? '?' + params : '')
}
function detailHref(id: string, search: string) {
  const params = new URLSearchParams(search); params.set('run', id)
  return '/runs?' + params
}
function formatDate(value: string | null) {
  return value ? <time dateTime={value}>{new Date(value).toLocaleString('ru-RU')}</time> : '—'
}
function displayValue(value: number | null) {
  return value === null ? '—' : value.toLocaleString('ru-RU', { maximumFractionDigits: 6 })
}
function presetRevision(run: RunHistorySummary) {
  return run.preset_id ? <a href="/run-presets">{run.preset_id} · версия {run.revision ?? '—'}</a> : '—'
}

export function Runs({ id, search }: { id: string; search: string }) {
  return id ? <RunDetails key={id} id={id} search={search} /> : <RunList key={search} search={search} />
}

function RunList({ search }: { search: string }) {
  const selectedIds = getSelectedRunIds(search)
  const selected = new Set(selectedIds)
  const parsedFilters = useMemo(() => readFilters(search), [search])
  const filters = parsedFilters.filters
  const sort = new URLSearchParams(search).get('sort') ?? '-started_at'
  const cursors = new URLSearchParams(search).getAll('cursor')
  const cursor = cursors.at(-1) ?? null
  const [draft, setDraft] = useState(() => draftFromSearch(search))
  const load = useCallback((signal: AbortSignal) => performanceApi.listRunsV2(filters, sort, cursor, signal), [
    filters, sort, cursor,
  ])
  const runs = useResource(load, 15000)
  const updateSelection = (id: string, checked: boolean) => {
    const next = new URLSearchParams(search)
    const ids = getSelectedRunIds(search).filter((value) => value !== id)
    if (checked && ids.length < 10 && isRunId(id)) ids.push(id)
    next.delete('runId'); ids.forEach((value) => next.append('runId', value))
    pushRunsUrl(next)
  }
  const applyFilters = () => {
    const next = new URLSearchParams(search); next.delete('cursor')
    const value = filtersFromDraft(draft)
    if (Object.keys(value).length) next.set('filters', JSON.stringify(value))
    else next.delete('filters')
    pushRunsUrl(next)
  }
  const resetFilters = () => {
    const next = new URLSearchParams(search)
    next.delete('filters'); next.delete('cursor'); next.delete('sort')
    setDraft(emptyDraft); pushRunsUrl(next)
  }
  const setSort = (value: string) => {
    const next = new URLSearchParams(search); next.set('sort', value); next.delete('cursor'); pushRunsUrl(next)
  }
  const nextPage = (value: string) => {
    const next = new URLSearchParams(search); next.delete('cursor')
    cursors.forEach((item) => next.append('cursor', item)); next.append('cursor', value); pushRunsUrl(next)
  }
  const previousPage = () => {
    const next = new URLSearchParams(search); const values = next.getAll('cursor')
    next.delete('cursor'); values.slice(0, -1).forEach((item) => next.append('cursor', item)); pushRunsUrl(next)
  }
  const quickSevenDays = () => {
    const today = new Date(), from = new Date(today)
    from.setDate(today.getDate() - 6)
    const date = (value: Date) => `${value.getFullYear()}-${String(value.getMonth() + 1).padStart(2, '0')}-${String(value.getDate()).padStart(2, '0')}`
    setDraft((current) => ({ ...current, from: date(from), to: date(today) }))
  }
  return <section aria-label="История запусков">
    {parsedFilters.invalid && <p className="notice" role="alert">Некорректные фильтры в адресе. Используются безопасные значения; исправьте фильтры или сбросьте их.</p>}
    <form className="run-filters" onSubmit={(event) => { event.preventDefault(); applyFilters() }}>
      <h3>Фильтры истории</h3>
      <div className="filter-grid">
        <label>Начало с<input type="date" value={draft.from} onChange={(event) => setDraft({ ...draft, from: event.target.value })} /></label>
        <label>Начало по<input type="date" value={draft.to} onChange={(event) => setDraft({ ...draft, to: event.target.value })} /></label>
        <label>Статус<select value={draft.status} onChange={(event) => setDraft({ ...draft, status: event.target.value })}>
          <option value="">Любой</option>{Object.entries(statusLabels).map(([key, label]) => <option key={key} value={key}>{label}</option>)}
        </select></label>
        <label>RunPreset ID<input value={draft.preset_id} onChange={(event) => setDraft({ ...draft, preset_id: event.target.value })} /></label>
        <label>Git branch<input value={draft.git_branch} onChange={(event) => setDraft({ ...draft, git_branch: event.target.value })} /></label>
        <label>Git commit<input value={draft.git_revision} onChange={(event) => setDraft({ ...draft, git_revision: event.target.value })} /></label>
        <label>Machine<input value={draft.machine_name} onChange={(event) => setDraft({ ...draft, machine_name: event.target.value })} /></label>
        <label>Build profile<input value={draft.build_profile} onChange={(event) => setDraft({ ...draft, build_profile: event.target.value })} /></label>
        <label>Source<input value={draft.source} onChange={(event) => setDraft({ ...draft, source: event.target.value })} /></label>
        <label>Case<input value={draft.case_name} onChange={(event) => setDraft({ ...draft, case_name: event.target.value })} /></label>
        <label>Источник времени<select value={draft.case_source} onChange={(event) => setDraft({ ...draft, case_source: event.target.value as FilterDraft['case_source'] })}>
          <option value="cpu">CPU</option><option value="real">Real</option><option value="manual">Manual</option>
        </select></label>
      </div>
      <div className="panel-actions">
        <button type="submit">Применить фильтры</button>
        <button type="button" onClick={quickSevenDays}>Последние 7 дней</button>
        <button type="button" onClick={resetFilters}>Сбросить</button>
      </div>
    </form>
    <div className="panel-actions selection-toolbar">
      <strong aria-live="polite">Выбрано запусков: {selectedIds.length}</strong>
      <button type="button" disabled={selectedIds.length < 2} onClick={() => {
        window.history.pushState({}, '', compareHref(selectedIds)); window.dispatchEvent(new PopStateEvent('popstate'))
      }}>Сравнить выбранные</button>
      <button type="button" disabled={!selectedIds.length} onClick={() => {
        const next = new URLSearchParams(search); next.delete('runId'); pushRunsUrl(next)
      }}>Очистить выбор</button>
      <label>Сортировка<select aria-label="Сортировка запусков" value={sort} onChange={(event) => setSort(event.target.value)}>
        <option value="-started_at">Сначала новые</option><option value="started_at">Сначала старые</option>
        <option value="-ended_at">Окончание: новые</option><option value="status">Статус</option><option value="source">Источник</option>
      </select></label>
      <button type="button" onClick={runs.refresh}>Обновить</button>
    </div>
    {runs.loading && <LoadingState label="Загружаем историю запусков…" />}
    {runs.error && <ErrorState error={runs.error} retry={runs.refresh} />}
    {runs.value && (runs.value.items.length > 0
      ? <div className="table-scroll"><table>
        <caption>Сохранённые запуски</caption>
        <thead><tr><th scope="col">Выбор</th><th scope="col">Run ID / детали</th><th scope="col">Начало</th><th scope="col">Статус</th><th scope="col">RunPreset / revision</th><th scope="col">Git / dirty / branch</th><th scope="col">Build / source</th><th scope="col">Machine</th><th scope="col">Cases</th></tr></thead>
        <tbody>{runs.value.items.map((run) => <tr key={run.run_id}>
          <td><input type="checkbox" aria-label={'Выбрать запуск ' + run.run_id} checked={selected.has(run.run_id)}
            disabled={!selected.has(run.run_id) && selectedIds.length >= 10}
            onChange={(event) => updateSelection(run.run_id, event.target.checked)} /></td>
          <th scope="row"><a href={detailHref(run.run_id, search)}>{run.run_id}</a></th>
          <td>{formatDate(run.started_at)}</td><td>{statusLabels[run.status]}</td><td>{presetRevision(run)}</td>
          <td><code>{run.git_revision?.slice(0, 12) ?? '—'}</code><br />{run.git_dirty === null ? '—' : run.git_dirty ? 'dirty' : 'clean'}<br />{run.git_branch ?? '—'}</td>
          <td>{run.build_profile ?? '—'} / {run.source}</td><td>{run.machine_name ?? '—'}</td><td>{run.case_count}</td>
        </tr>)}</tbody>
      </table></div>
      : <EmptyState title="Нет сохранённых запусков" detail="Для выбранных фильтров нет завершённых запусков." />)}
    <nav className="panel-actions" aria-label="Страницы истории">
      <button type="button" disabled={!cursors.length} onClick={previousPage}>Предыдущая страница</button>
      <button type="button" disabled={!runs.value?.next_cursor} onClick={() => { if (runs.value?.next_cursor) nextPage(runs.value.next_cursor) }}>Следующая страница</button>
    </nav>
  </section>
}

function RunDetails({ id, search }: { id: string; search: string }) {
  const [caseCursors, setCaseCursors] = useState<string[]>([])
  const [metricCursors, setMetricCursors] = useState<string[]>([])
  const [aggregateCursors, setAggregateCursors] = useState<string[]>([])
  const [artifactCursors, setArtifactCursors] = useState<string[]>([])
  const load = useCallback((signal: AbortSignal) => performanceApi.getRunV2(id, {
    caseCursor: caseCursors.at(-1), metricCursor: metricCursors.at(-1),
    aggregateCursor: aggregateCursors.at(-1), artifactCursor: artifactCursors.at(-1),
  }, signal), [id, caseCursors, metricCursors, aggregateCursors, artifactCursors])
  const run = useResource(load)
  const value = run.value as RunHistoryDetail | undefined
  return <>
    <a href={listHref(search)}>Все сохранённые запуски</a>
    {run.loading && <LoadingState label="Загружаем детали запуска…" />}
    {run.error && <ErrorState error={run.error} retry={run.refresh} />}
    {value && <section className="job-details" aria-label="Детали запуска">
      <h3>Запуск <code>{value.run_id}</code></h3>
      <dl>
        <dt>Статус</dt><dd>{statusLabels[value.status]}</dd><dt>Источник</dt><dd>{value.source}</dd>
        <dt>Создан</dt><dd>{formatDate(value.created_at)}</dd>
        <dt>Начало / окончание</dt><dd>{formatDate(value.started_at)} / {formatDate(value.ended_at)}</dd>
        <dt>RunPreset</dt><dd>{value.preset.preset_id ? <a href="/run-presets">{value.preset.preset_id} · revision {value.preset.revision ?? '—'}</a> : '—'}</dd>
      </dl>
      {value.failure_reason && <Notice><strong>Ошибка запуска:</strong> {value.failure_reason}</Notice>}
      <h4>Неизменяемая конфигурация</h4>
      <pre className="job-log" tabIndex={0}>{JSON.stringify(value.config, null, 2)}</pre>
      <h4>Окружение и provenance</h4>
      <dl>{Object.entries(value.provenance).map(([key, item]) => <div key={key}><dt>{key}</dt><dd>{item === null ? '—' : typeof item === 'object' ? JSON.stringify(item) : String(item)}</dd></div>)}</dl>
      <h4>Benchmark cases</h4>
      {value.cases.items.length ? value.cases.items.map((item) => {
        const metrics = value.metrics.items.filter((metric) => metric.case_key === item.case_id)
        let caseName = item.case_id
        try { const parsed: unknown = JSON.parse(item.case_id); if (Array.isArray(parsed)) caseName = String(parsed[0]) } catch { /* retain canonical identity */ }
        return <section key={item.case_id} className="run-case">
          <h5>{caseName}</h5><p>{outcomeLabels[item.outcome]} · {item.sample_count} repetitions</p>
          {metrics.length > 0 && <div className="table-scroll"><table><thead><tr><th>Metric</th><th>Min</th><th>Max</th><th>Mean</th><th>Unit</th></tr></thead>
            <tbody>{metrics.map((metric) => <tr key={metric.metric_id}><th>{metric.metric_id}</th><td>{displayValue(metric.minimum)}</td><td>{displayValue(metric.maximum)}</td><td>{displayValue(metric.mean)}</td><td>{metric.unit}</td></tr>)}</tbody>
          </table></div>}
          <CaseSamples runId={id} caseId={item.case_id} enabled={item.outcome === 'measured'} />
        </section>
      }) : <Notice>Кейсы недоступны для этого Run.</Notice>}
      <CursorControls label="Кейсы" next={value.cases.next_cursor} cursors={caseCursors} setCursors={setCaseCursors} />
      <h4>Stored aggregates</h4>
      {value.aggregates.items.length ? <ul>{value.aggregates.items.map((item, index) => <li key={item.case_key + item.metric_id + item.aggregate_name + index}>{item.metric_id} · {item.aggregate_name}: {displayValue(item.value)} {item.unit ?? ''}</li>)}</ul> : <Notice>Агрегаты отсутствуют.</Notice>}
      <CursorControls label="Агрегаты" next={value.aggregates.next_cursor} cursors={aggregateCursors} setCursors={setAggregateCursors} />
      <h4>Raw reports, logs and artifacts</h4>
      {value.artifacts.items.length ? <ul>{value.artifacts.items.map((item) => <li key={item.artifact_id}>
        {item.availability === 'available' ? <a href={'/api/v2/runs/' + encodeURIComponent(id) + '/artifacts/' + encodeURIComponent(item.artifact_id)}>{item.path}</a> : <span>{item.path} — {item.availability}</span>}
        {' · '}{item.type} · {item.byte_size} bytes
      </li>)}</ul> : <Notice>Артефакты отсутствуют.</Notice>}
      <CursorControls label="Артефакты" next={value.artifacts.next_cursor} cursors={artifactCursors} setCursors={setArtifactCursors} />
      <CursorControls label="Метрики" next={value.metrics.next_cursor} cursors={metricCursors} setCursors={setMetricCursors} />
    </section>}
  </>
}

function CursorControls({ label, next, cursors, setCursors }: {
  label: string; next: string | null; cursors: string[]
  setCursors: Dispatch<SetStateAction<string[]>>
}) {
  if (!cursors.length && !next) return null
  return <nav className="panel-actions" aria-label={'Страницы: ' + label}>
    <button type="button" disabled={!cursors.length} onClick={() => setCursors((current) => current.slice(0, -1))}>Предыдущая страница {label}</button>
    <button type="button" disabled={!next} onClick={() => { if (next) setCursors((current) => [...current, next]) }}>Следующая страница {label}</button>
  </nav>
}

function CaseSamples({ runId, caseId, enabled }: { runId: string; caseId: string; enabled: boolean }) {
  const [expanded, setExpanded] = useState(false)
  const [cursor, setCursor] = useState<string | null>(null)
  const [loading, setLoading] = useState(false)
  const [error, setError] = useState<Error>()
  const [data, setData] = useState<Awaited<ReturnType<typeof performanceApi.getCaseSamplesV2>>>()
  const controller = useRef<AbortController | null>(null)
  useEffect(() => () => controller.current?.abort(), [])
  const loadSamples = async (nextCursor: string | null) => {
    controller.current?.abort()
    const active = new AbortController()
    controller.current = active
    setLoading(true); setError(undefined)
    try {
      const result = await performanceApi.getCaseSamplesV2(runId, caseId, nextCursor, active.signal)
      if (!active.signal.aborted) { setData(result); setCursor(nextCursor) }
    } catch (reason) {
      if (!active.signal.aborted) setError(reason instanceof Error ? reason : new Error(String(reason)))
    } finally {
      if (!active.signal.aborted) setLoading(false)
    }
  }
  const toggle = () => {
    if (expanded) { controller.current?.abort(); setExpanded(false) }
    else { setExpanded(true); void loadSamples(null) }
  }
  return <div className="panel-actions">
    <button type="button" disabled={!enabled} aria-expanded={expanded} onClick={toggle}>Показать повторы</button>
    {expanded && <>
      {loading && <LoadingState label="Загружаем повторы…" />}
      {error && <ErrorState error={error} retry={() => { void loadSamples(cursor) }} />}
      {data && <ul>{data.items.map((sample) => <li key={sample.metric_id + sample.repetition}>{sample.metric_id}: {displayValue(sample.value)} {sample.unit} · repetition {sample.repetition}</li>)}</ul>}
      {data?.next_cursor && <button type="button" disabled={loading} onClick={() => { void loadSamples(data.next_cursor) }}>Следующие повторы</button>}
    </>}
  </div>
}

export function CompareHandoff({ search }: { search: string }) {
  const ids = getSelectedRunIds(search)
  return <section aria-label="Выбранные запуски для сравнения">
    <p>Переданы упорядоченные идентификаторы запусков. Числовые результаты здесь не вычисляются.</p>
    {ids.length < 2 && <Notice>Для сравнения выберите минимум два различных Run.</Notice>}
    <ol>{ids.map((id) => <li key={id}><a href={(() => { const params = new URLSearchParams(search); params.set('run', id); return '/runs?' + params })()}>{id}</a></li>)}</ol>
    <div className="panel-actions"><a href={'/runs?' + new URLSearchParams(search)}>Вернуться к истории запусков</a></div>
  </section>
}
