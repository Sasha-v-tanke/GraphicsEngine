import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, describe, expect, it, vi } from 'vitest'
import { App } from '../main'
import type { PerformanceHubApi } from '../api/client'
import { compareHref, getSelectedRunIds, normalizeRoute } from '../routes'

const roots: Root[] = []

function render(app: React.ReactNode) {
  const host = document.createElement('div')
  document.body.append(host)
  const root = createRoot(host)
  roots.push(root)
  root.render(app)
  return { host, root }
}

afterEach(() => {
  for (const root of roots.splice(0)) root.unmount()
  document.body.replaceChildren()
  vi.restoreAllMocks()
})

describe('Performance Hub shell', () => {
  it('does not repeat the health request after its result rerenders the app', async () => {
    const fetchMock = vi.spyOn(globalThis, 'fetch').mockImplementation(async (url) => String(url).startsWith('/api/v2/runs/')
      ? new Response(JSON.stringify({ error: { code: 'run_not_found', message: 'not found' } }), { status: 404 })
      : new Response(JSON.stringify(url === '/health'
        ? { status: 'ok', version: '0.1.0', detail: 'Storage available' }
        : url === '/api/v1/build-profiles' ? { items: [] }
          : { items: [], available: false, total: 0, offset: 0, limit: 20 })))
    const { root } = render(<App />)
    await act(async () => { root.render(<App />) })
    expect(fetchMock.mock.calls.filter(([url]) => url === '/health')).toHaveLength(1)
  })

  it('renders an API error and retries health on demand', async () => {
    window.history.replaceState({}, '', '/status')
    const api: PerformanceHubApi = { health: vi.fn().mockRejectedValueOnce(new Error('offline')).mockResolvedValueOnce({ status: 'ok', version: '0.1.0', detail: 'Storage available' }) }
    const { host } = render(<App api={api} />)
    await act(async () => {})
    expect(host.querySelector('[role="alert"]')?.textContent).toContain('offline')
    await act(async () => { (host.querySelector('[role="alert"] button') as HTMLButtonElement).click() })
    expect(api.health).toHaveBeenCalledTimes(2)
    expect(host.querySelector('[role="status"]')?.textContent).toContain('работает')
  })

  it('keeps keyboard-visible navigation limited to enabled routes', async () => {
    const api: PerformanceHubApi = { health: vi.fn().mockResolvedValue({ status: 'ok', version: '0.1.0', detail: 'Storage available' }) }
    const { host } = render(<App api={api} />)
    await act(async () => {})
    const skip = host.querySelector('.skip-link') as HTMLAnchorElement
    skip.focus()
    expect(document.activeElement).toBe(skip)
    expect(host.querySelector('a[href="/compare"]')?.textContent).toContain('Сравнение')
  })

  it('opens the service status page from the backend indicator', async () => {
    window.history.replaceState({}, '', '/benchmarks')
    const api: PerformanceHubApi = { health: vi.fn().mockResolvedValue({ status: 'degraded', version: '0.1.0', detail: 'Storage unavailable' }) }
    const { host } = render(<App api={api} />)
    await act(async () => {})
    await act(async () => (host.querySelector('.status-link') as HTMLButtonElement).click())
    expect(window.location.pathname).toBe('/status')
    expect(host.querySelector('.health')?.textContent).toContain('Хранилище недоступно')
  })

  it.each(['/compare', '/metrics', '/dashboards', '/profiler'])('redirects disabled direct link %s to benchmarks', async (path) => {
    expect(normalizeRoute('/compare')).toBe('/benchmarks')
    expect(normalizeRoute('/profiler')).toBe('/benchmarks')
    expect(normalizeRoute('/unknown')).toBe('/benchmarks')
    expect(normalizeRoute('/runs')).toBe('/runs')
    window.history.replaceState({}, '', path)
    const api: PerformanceHubApi = { health: vi.fn().mockResolvedValue({ status: 'ok', version: '0.1.0', detail: 'Storage available' }) }
    const { host } = render(<App api={api} />)
    await act(async () => {})
    expect(window.location.pathname).toBe('/benchmarks')
    expect(host.querySelector('main h2')?.textContent).toBe('Бенчмарки')
  })

  it('preserves benchmark search and routes to Run details after browser history navigation', async () => {
    window.history.replaceState({}, '', '/benchmarks?q=renderer')
    const api: PerformanceHubApi = { health: vi.fn().mockResolvedValue({ status: 'ok', version: '0.1.0', detail: 'Storage available' }) }
    const { host } = render(<App api={api} />)
    await act(async () => {})
    expect((host.querySelector('input[type="search"]') as HTMLInputElement).value).toBe('renderer')
    await act(async () => {
      window.history.pushState({}, '', '/benchmarks?q=ecs')
      window.dispatchEvent(new PopStateEvent('popstate'))
    })
    expect((host.querySelector('input[type="search"]') as HTMLInputElement).value).toBe('ecs')
    await act(async () => {
      window.history.pushState({}, '', '/runs?run=bc8e9ca9-597d-4c7c-a04b-c5dd851d6827')
      window.dispatchEvent(new PopStateEvent('popstate'))
    })
    expect(host.querySelector('a[href="/runs"]')?.textContent).toBe('История запусков')
    expect(host.textContent).toContain('Все сохранённые запуски')
  })
})


it('preserves ordered unique Run IDs in Compare URLs and rejects malformed IDs', () => {
  const first = 'bc8e9ca9-597d-4c7c-a04b-c5dd851d6827'
  const second = '34bacf4e-6f26-4135-9d1d-ac4f4209812e'
  const third = 'f7a10f55-1f30-4c84-9d85-21ed6b77d8a1'
  const url = compareHref([first, second, first, third])
  expect(getSelectedRunIds(url.slice(url.indexOf('?')))).toEqual([first, second, third])
  expect(getSelectedRunIds('?runId=bad&runId=' + first + '&runId=' + first)).toEqual([first])
})
