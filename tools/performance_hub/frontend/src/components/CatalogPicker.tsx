import { useCallback, useEffect, useRef, useState } from 'react'
import { performanceApi, PerformanceApiError, type CatalogCase } from '../api/performance'
import { useResource } from '../useResource'
import { BenchmarkLauncher, type BenchmarkCatalogView, type BenchmarkSubsystem } from './BenchmarkLauncher'
import { Diagnostic, ErrorState, LoadingState, Notice } from './states'

export type CaseSelection = { profile: string; cases: string[] }

function groupCases(cases: readonly CatalogCase[]): BenchmarkSubsystem[] {
  const subsystems = new Map<string, Map<string, { id: string; name: string; arguments?: string }[]>>()
  for (const item of cases) {
    const subsystem = item.subsystem ?? 'Прочие бенчмарки'
    const groups = subsystems.get(subsystem) ?? new Map()
    const children = groups.get(item.group) ?? []
    children.push({ id: item.name, name: item.name, arguments: item.parameters ?? undefined })
    groups.set(item.group, children)
    subsystems.set(subsystem, groups)
  }
  return [...subsystems].map(([name, groups]) => ({
    name, benchmarks: [...groups].map(([name, cases]) => ({ name, cases })),
  }))
}

export function CatalogPicker({ selection, onChange, query, onQueryChange, onBuild, buildVersion, onContinue, onSelectionReady }: {
  selection: CaseSelection
  onChange(selection: CaseSelection): void
  query: string
  onQueryChange(query: string): void
  onBuild?(id: string): void
  buildVersion?: string
  onContinue?(selection: CaseSelection): void
  onSelectionReady?(ready: boolean): void
}) {
  const profiles = useResource(performanceApi.buildProfiles)
  const items = profiles.value?.items ?? []
  const profileId = selection.profile || items.find((item) => item.supported)?.id || items[0]?.id || ''
  const profile = items.find((item) => item.id === profileId)
  const loadCatalog = useCallback((signal: AbortSignal) => {
    return profile?.supported ? performanceApi.catalog(profileId, signal) : Promise.resolve(undefined)
  }, [profile?.supported, profileId])
  const catalog = useResource(loadCatalog)
  const refreshCatalog = catalog.refresh
  const lastBuild = useRef(buildVersion)
  useEffect(() => {
    if (lastBuild.current === buildVersion) return
    lastBuild.current = buildVersion
    if (profile?.supported) refreshCatalog()
  }, [buildVersion, profile?.supported, refreshCatalog])
  const [building, setBuilding] = useState(false)
  const [buildError, setBuildError] = useState<Error>()
  const snapshot = catalog.value
  const diagnostic = snapshot ? 'Выбранный каталог пока недоступен.'
    : profile?.diagnostic ? 'Профиль сборки недоступен.' : 'Выберите поддерживаемый профиль сборки.'
  const selected = new Set(selection.cases)
  const validCases = snapshot?.status === 'ready'
    ? snapshot.cases.filter((item) => selected.has(item.name)).map((item) => item.name)
    : []
  const invalidCases = snapshot?.status === 'ready' && validCases.length !== selected.size
  const error = profiles.error ?? catalog.error
  const selectionReady = !error && !invalidCases && validCases.length > 0 && validCases.length <= 200
  useEffect(() => { onSelectionReady?.(selectionReady) }, [selectionReady, onSelectionReady])
  let view: BenchmarkCatalogView
  if (error instanceof PerformanceApiError && error.code === 'catalog_unavailable') {
    view = { state: 'unavailable', detail: 'Проверьте, настроен ли runner бенчмарков.' }
  } else if (error) {
    view = { state: 'error', error, retry: profiles.error ? profiles.refresh : catalog.refresh }
  } else if (snapshot?.status === 'ready') {
    view = {
      state: 'ready', subsystems: groupCases(snapshot.cases), selected,
      onSelectionChange: (cases) => onChange({ profile: profileId, cases: [...cases] }),
    }
  } else if (snapshot?.status === 'not_built' || snapshot?.status === 'stale') {
    view = { state: snapshot.status, detail: diagnostic }
  } else if (snapshot?.status === 'error') {
    view = { state: 'error', error: new Error(diagnostic), retry: catalog.refresh }
  } else {
    view = { state: 'unavailable', detail: diagnostic }
  }

  async function build() {
    setBuilding(true)
    setBuildError(undefined)
    try {
      const job = await performanceApi.build(profileId)
      onBuild?.(job.id)
    } catch (reason) {
      setBuildError(reason instanceof Error ? reason : new Error(String(reason)))
    } finally {
      setBuilding(false)
    }
  }

  const loading = profiles.loading || (profile?.supported && catalog.loading)
  return <>
    <label className="control"><span>Профиль сборки</span>
      <select value={profileId} disabled={building || !items.length} onChange={(event) => {
        setBuildError(undefined)
        onChange({ profile: event.target.value, cases: [] })
      }}>
        {!profile && <option value={profileId}>{profileId || 'Нет профилей сборки'}</option>}
        {items.map((item) => <option key={item.id} value={item.id}>
          {item.id}{item.supported ? '' : ' (недоступен)'}
        </option>)}
      </select>
    </label>
    {onBuild && <div className="panel-actions">
      <button type="button" disabled={building || !profile?.build_available} onClick={() => void build()}>Собрать бенчмарки</button>
      <button type="button" disabled={loading} onClick={profiles.error ? profiles.refresh : catalog.refresh}>Обновить каталог</button>
    </div>}
    {buildError && <ErrorState error={buildError} />}
    {loading
      ? <><LoadingState label="Загружаем каталог бенчмарков…" />
        <BenchmarkLauncher catalog={{ state: 'loading' }} query={query} onQueryChange={onQueryChange} /></>
      : <BenchmarkLauncher catalog={view} query={query} onQueryChange={onQueryChange} />}
    {!loading && <>
      <Diagnostic detail={profile?.diagnostic} />
      <Diagnostic detail={snapshot?.diagnostic} />
      {error instanceof PerformanceApiError && error.code === 'catalog_unavailable' && <Diagnostic detail={error.message} />}
    </>}
    {invalidCases && <Notice>
      Некоторые выбранные кейсы больше не зарегистрированы в этом профиле.
      <button type="button" onClick={() => onChange({ profile: profileId, cases: validCases })}>Убрать недоступные кейсы</button>
    </Notice>}
    {onContinue && <button type="button" disabled={!selectionReady}
      onClick={() => onContinue({ profile: profileId, cases: validCases })}>Создать пресет из выбранных кейсов</button>}
  </>
}
