import { StrictMode, useCallback, useEffect, useMemo, useRef, useState } from 'react'
import { createRoot } from 'react-dom/client'
import { createApi, type PerformanceHubApi } from './api/client'
import { useHealth } from './useHealth'
import { CatalogPicker, type CaseSelection } from './components/CatalogPicker'
import { CompareHandoff, Runs } from './components/Runs'
import { JobsPanel } from './components/JobsPanel'
import { RunPresets } from './components/RunPresets'
import { ErrorState, LoadingState } from './components/states'
import { normalizeRoute, routes } from './routes'
import './styles.css'

const healthStatus = { ok: 'работает', degraded: 'ограниченная работа' }
const storageStatus: Record<string, string> = {
  'Storage available': 'Хранилище доступно',
  'Storage unavailable': 'Хранилище недоступно',
}

function navigate(path: string) {
  window.history.pushState({}, '', path)
  window.dispatchEvent(new PopStateEvent('popstate'))
}

function App({ api }: { api?: PerformanceHubApi }) {
  const defaultApi = useMemo(() => createApi(), [])
  const activeApi = api ?? defaultApi
  const [route, setRoute] = useState(() => normalizeRoute(window.location.pathname))
  const [urlSearch, setUrlSearch] = useState(() => window.location.search)
  const previousRoute = useRef(route)
  const routeHeading = useRef<HTMLHeadingElement>(null)
  useEffect(() => {
    if (previousRoute.current !== route) {
      previousRoute.current = route
      routeHeading.current?.focus()
    }
  }, [route])
  const { health, error: healthError, loading, refresh: loadHealth } = useHealth(activeApi)

  useEffect(() => {
    const canonicalize = () => {
      const normalized = normalizeRoute(window.location.pathname)
      if (normalized !== window.location.pathname) window.history.replaceState({}, '', normalized)
      return normalized
    }
    const listener = () => {
      setRoute(canonicalize())
      setUrlSearch(window.location.search)
    }
    canonicalize()
    window.addEventListener('popstate', listener)
    return () => window.removeEventListener('popstate', listener)
  }, [])

  const replaceSearch = useCallback((params: URLSearchParams) => {
    window.history.replaceState({}, '', `${window.location.pathname}${params.size ? `?${params}` : ''}`)
    window.dispatchEvent(new PopStateEvent('popstate'))
  }, [])

  const setBenchmarkQuery = useCallback((query: string) => {
    const params = new URLSearchParams(window.location.search)
    if (query) params.set('q', query); else params.delete('q')
    replaceSearch(params)
  }, [replaceSearch])

  const [selection, setSelection] = useState<CaseSelection>({ profile: '', cases: [] })
  const [presetSelection, setPresetSelection] = useState<CaseSelection>()
  const [completedBuild, setCompletedBuild] = useState('')
  const handleBuildCompleted = useCallback((id: string) => setCompletedBuild(id), [])
  const params = new URLSearchParams(urlSearch)
  const selectJob = (id: string) => {
    const next = new URLSearchParams(window.location.pathname === '/benchmarks' ? window.location.search : '')
    next.set('job', id)
    navigate(`/benchmarks?${next}`)
  }
  const currentRoute = routes.find((item) => item.path === route)
  return <div className="app-shell">
    <a className="skip-link" href="#content">Перейти к содержимому</a>
    <aside>
      <h1>Performance Hub</h1>
      <nav aria-label="Основная навигация"><ul>{routes.map((item) => <li key={item.path}>{item.enabled
        ? <a aria-current={route === item.path ? 'page' : undefined} href={item.path} onClick={(event) => {
          if (event.ctrlKey || event.metaKey || event.shiftKey || event.altKey) return
          if (item.path === '/run-presets') setPresetSelection(undefined)
          event.preventDefault()
          navigate(item.path)
        }}>{item.label}</a>
        : <span aria-disabled="true" title="Раздел пока недоступен">{item.label}</span>
      }</li>)}</ul></nav>
      <button className="status-link" type="button" onClick={() => navigate('/status')}>Сервер: {loading ? 'проверка' : health ? healthStatus[health.status] : 'недоступен'}</button>
    </aside>
    <main id="content" tabIndex={-1}>
      <header><p className="eyebrow">Замеры производительности</p><h2 ref={routeHeading} tabIndex={-1}>{currentRoute?.label}</h2></header>
      {route === '/benchmarks' && <>
        <CatalogPicker selection={selection} onChange={setSelection}
          query={params.get('q') ?? ''} onQueryChange={setBenchmarkQuery} onBuild={selectJob} buildVersion={completedBuild}
          onContinue={(cases) => { setPresetSelection(cases); navigate('/run-presets') }} />
        <JobsPanel jobId={params.get('job') ?? ''} selectJob={selectJob} onBuildCompleted={handleBuildCompleted} />
      </>}
      {route === '/run-presets' && <RunPresets initial={presetSelection}
        onStarted={(id) => { if (window.location.pathname === '/run-presets') selectJob(id) }} />}
      {route === '/runs' && <Runs id={params.get('run') ?? ''} search={urlSearch} />}
      {route === '/compare' && <CompareHandoff search={urlSearch} />}
      {route === '/status' && <section className="health"><h2>Состояние сервера</h2>{loading && <LoadingState label="Проверяем состояние сервера…" />}{healthError && <ErrorState error={healthError} retry={loadHealth} />}{health && <p role="status"><strong>{healthStatus[health.status]}</strong>{health.version ? ` · ${health.version}` : ''}{health.detail ? ` · ${storageStatus[health.detail] ?? health.detail}` : ''}</p>}</section>}
    </main>
  </div>
}

const rootElement = document.getElementById('root')
if (rootElement) createRoot(rootElement).render(<StrictMode><App /></StrictMode>)
export { App }
