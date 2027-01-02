
export type Route = { path: string; label: string; enabled: boolean }
export const routes: Route[] = [
  { path: '/status', label: 'Состояние сервиса', enabled: true },
  { path: '/benchmarks', label: 'Бенчмарки', enabled: true },
  { path: '/run-presets', label: 'Пресеты', enabled: true },
  { path: '/runs', label: 'История запусков', enabled: true },
  { path: '/compare', label: 'Сравнение', enabled: true },
  { path: '/metrics', label: 'Метрики', enabled: false },
  { path: '/dashboards', label: 'Дашборды', enabled: false },
  { path: '/profiler', label: 'Профилировщик', enabled: false },
]
const RUN_ID = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i
export function isRunId(value: string) { return RUN_ID.test(value) }
export function getSelectedRunIds(search: string) {
  const unique = new Set<string>()
  for (const id of new URLSearchParams(search).getAll('runId')) {
    if (isRunId(id) && !unique.has(id) && unique.size < 10) unique.add(id)
  }
  return [...unique]
}
export function compareHref(ids: string[]) {
  const params = new URLSearchParams()
  for (const id of ids) if (isRunId(id) && !params.getAll('runId').includes(id) && params.getAll('runId').length < 10) params.append('runId', id)
  return '/compare?' + params
}
export function normalizeRoute(pathname: string) {
  return routes.some((route) => route.path === pathname && route.enabled) ? pathname : '/benchmarks'
}
export function runHref(id: string) { return '/runs?' + new URLSearchParams({ run: id }) }
