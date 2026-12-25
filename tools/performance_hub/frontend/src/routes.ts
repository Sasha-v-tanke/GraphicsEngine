export type Route = { path: string; label: string; enabled: boolean }

export const routes: Route[] = [
  { path: '/status', label: 'Состояние сервиса', enabled: true },
  { path: '/benchmarks', label: 'Бенчмарки', enabled: true },
  { path: '/run-presets', label: 'Пресеты', enabled: true },
  { path: '/runs', label: 'История запусков', enabled: true },
  { path: '/compare', label: 'Сравнение', enabled: false },
  { path: '/metrics', label: 'Метрики', enabled: false },
  { path: '/dashboards', label: 'Дашборды', enabled: false },
  { path: '/profiler', label: 'Профилировщик', enabled: false },
]

export function normalizeRoute(pathname: string) {
  return routes.some((route) => route.path === pathname && route.enabled) ? pathname : '/benchmarks'
}

export function runHref(id: string) {
  return '/runs?' + new URLSearchParams({ run: id })
}
