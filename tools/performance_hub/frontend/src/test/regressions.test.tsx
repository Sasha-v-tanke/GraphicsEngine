import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, expect, it, vi } from 'vitest'
import { createApi, type ServiceHealth, type PerformanceHubApi } from '../api/client'
import { useHealth } from '../useHealth'
import { CheckboxTree } from '../components/controls'
import { DataTable } from '../components/DataTable'
import { ErrorState } from '../components/states'
import { performanceApi, PerformanceApiError } from '../api/performance'
import { CatalogPicker } from '../components/CatalogPicker'
import { RunPresets } from '../components/RunPresets'
import { Runs } from '../components/Runs'

let root: Root
let host: HTMLDivElement
async function mount(element: React.ReactNode) {
  host = document.createElement('div')
  document.body.append(host)
  root = createRoot(host)
  await act(async () => root.render(element))
}
afterEach(async () => {
  if (root) await act(async () => root.unmount())
  document.body.replaceChildren()
  vi.restoreAllMocks()
})

it.each([
  { status: ['ok'], detail: 'Ready' },
  { status: 'ok', version: {}, detail: 'Ready' },
  { status: 'ok', detail: 12 },
  { status: 'ok', version: '0.1.0' },
  { status: 'unavailable', detail: 'Offline' },
  { status: 'unknown', detail: 'Unknown' },
])('rejects malformed health DTO %j', async (payload) => {
  vi.spyOn(globalThis, 'fetch').mockResolvedValue(new Response(JSON.stringify(payload)))
  await expect(createApi().health()).rejects.toThrow('не соответствует формату API')
})

it('ignores superseded health responses, errors and completion even when adapters ignore abort', async () => {
  const pending: { resolve(value: ServiceHealth): void; reject(error: Error): void; signal?: AbortSignal }[] = []
  const api: PerformanceHubApi = { health: (signal) => new Promise((resolve, reject) => pending.push({ resolve, reject, signal })) }
  function Harness({ client }: { client: PerformanceHubApi }) {
    const state = useHealth(client)
    return <><button onClick={state.refresh}>Refresh</button><output>{state.loading ? 'loading' : state.error?.message ?? state.health?.status}</output></>
  }
  await mount(<Harness client={api} />)
  await act(async () => host.querySelector('button')!.click())
  expect(pending[0].signal?.aborted).toBe(true)
  await act(async () => pending[0].resolve({ status: 'degraded', version: '0.1.0', detail: 'Storage unavailable' }))
  expect(host.querySelector('output')!.textContent).toBe('loading')
  await act(async () => pending[1].resolve({ status: 'ok', version: '0.1.0', detail: 'Storage available' }))
  expect(host.querySelector('output')!.textContent).toBe('ok')
  await act(async () => host.querySelector('button')!.click())
  const replacement: PerformanceHubApi = { health: vi.fn().mockRejectedValue(new Error('offline')) }
  await act(async () => root.render(<Harness client={replacement} />))
  await act(async () => pending[2].reject(new Error('stale error')))
  expect(host.querySelector('output')!.textContent).toBe('offline')
})

it('uses actual leaf IDs for Select All after the tree changes', async () => {
  const change = vi.fn()
  await mount(<CheckboxTree items={[{ id: 'new', label: 'New' }]} selected={new Set(['old'])} onChange={change} />)
  expect(host.querySelector('button')!.textContent).toBe('Выбрать все')
  await act(async () => host.querySelector('button')!.click())
  expect(change).toHaveBeenCalledWith(new Set(['new']))
})

it('selects a group and reports partial selection after a child is cleared', async () => {
  const children = [{ id: 'one', label: 'One' }, { id: 'two', label: 'Two' }]
  const change = vi.fn()
  await mount(<CheckboxTree items={[{ id: 'group', label: 'Group', children }]} selected={new Set()} onChange={change} />)
  const group = host.querySelector('li input') as HTMLInputElement
  await act(async () => group.click())
  expect(change).toHaveBeenCalledWith(new Set(['one', 'two']))
  await act(async () => root.render(<CheckboxTree items={[{ id: 'group', label: 'Group', children }]} selected={new Set(['one'])} onChange={change} />))
  expect(group.indeterminate).toBe(true)
  await act(async () => group.click())
  expect(change).toHaveBeenLastCalledWith(new Set(['one', 'two']))
})

it('paginates table rows and handles a shrinking dataset and empty state', async () => {
  const columns = [{ id: 'name', header: 'Name', cell: (row: string) => row }]
  await mount(<DataTable caption="История запусков" rows={['first', 'second', 'third']} columns={columns} rowKey={(row) => row} pageSize={2} />)
  expect(host.querySelector('tbody')!.textContent).toBe('firstsecond')
  await act(async () => (host.querySelectorAll('button')[1] as HTMLButtonElement).click())
  expect(host.querySelector('tbody')!.textContent).toBe('third')
  await act(async () => root.render(<DataTable caption="История запусков" rows={['first']} columns={columns} rowKey={(row) => row} pageSize={2} />))
  expect(host.querySelector('tbody')!.textContent).toBe('first')
  await act(async () => root.render(<DataTable caption="История запусков" rows={[]} columns={columns} rowKey={(row) => row} />))
  expect(host.querySelector('tbody')!.textContent).toBe('Нет записей')
})

it('paginates saved Runs using the opaque cursor returned by the API', async () => {
  const request = vi.spyOn(globalThis, 'fetch').mockImplementation(async (url) => new Response(JSON.stringify({
    items: [], next_cursor: String(url).includes('cursor=') ? null : 'cursor+/=',
  })))
  await mount(<Runs id="" />)
  const next = [...host.querySelectorAll('button')].find((item) => item.textContent === 'Следующая страница')!
  await act(async () => next.click())
  expect(request.mock.calls.map(([url]) => url)).toEqual([
    '/api/v1/runs?limit=20', '/api/v1/runs?limit=20&cursor=cursor%2B%2F%3D',
  ])
})

it.each([
  ['revision_conflict', 'Preset revision has changed', 409, 'Ревизия пресета изменилась. Обновите данные.'],
  ['invalid_selection', 'Build profile or benchmark cases are invalid', 422, 'Недопустимый профиль или набор кейсов.'],
  ['runner_busy', 'Benchmark execution domain is busy', 409, 'Runner бенчмарков занят.'],
  ['http_403', 'Request rejected', 403, 'Сервер отклонил запрос.'],
] as const)('localizes structured API error %s without losing diagnostics', async (code, message, status, label) => {
  vi.spyOn(globalThis, 'fetch').mockResolvedValue(new Response(JSON.stringify({ error: { code, message } }), { status }))
  const error = await performanceApi.getPreset('test').catch((reason: unknown) => reason)
  expect(error).toBeInstanceOf(PerformanceApiError)
  expect(error).toMatchObject({ code, message, status })
  await mount(<ErrorState error={error as Error} />)
  const alert = host.querySelector('[role="alert"]')!
  expect(alert.querySelector('p')?.textContent).toBe(label)
  expect(alert.querySelector('details p')?.textContent).toBe(message)
})

it.each([
  new PerformanceApiError('future_code', 'Preset revision has changed', 409),
  new PerformanceApiError('constructor', 'Raw diagnostic /tmp/example', 500),
  new Error('Preset revision has changed'),
])('preserves unrecognized errors without guessing from their message', async (error) => {
  await mount(<ErrorState error={error} />)
  expect(host.querySelector('[role="alert"] p')?.textContent).toBe(error.message)
  expect(host.querySelector('details')).toBeNull()
})

it.each(['stale', 'not_built', 'error', 'unsupported'] as const)('preserves catalog diagnostics for %s', async (status) => {
  vi.spyOn(performanceApi, 'buildProfiles').mockResolvedValue({
    items: [{ id: 'benchmark', supported: true, build_available: true, diagnostic: 'Profile diagnostic' }],
  })
  vi.spyOn(performanceApi, 'catalog').mockResolvedValue({ status, cases: [], diagnostic: 'Raw catalog diagnostic' })
  await mount(<CatalogPicker selection={{ profile: 'benchmark', cases: ['BM_Smoke'] }} onChange={vi.fn()} query="" onQueryChange={vi.fn()} onContinue={vi.fn()} />)
  expect([...host.querySelectorAll('details p')].map((item) => item.textContent)).toEqual(['Profile diagnostic', 'Raw catalog diagnostic'])
  expect([...host.querySelectorAll('button')].find((item) => item.textContent === 'Создать пресет из выбранных кейсов')?.disabled).toBe(true)
})

it('preserves catalog unavailable API diagnostics', async () => {
  vi.spyOn(performanceApi, 'buildProfiles').mockRejectedValue(new PerformanceApiError('catalog_unavailable', 'Raw API diagnostic', 503))
  await mount(<CatalogPicker selection={{ profile: '', cases: [] }} onChange={vi.fn()} query="" onQueryChange={vi.fn()} />)
  expect(host.textContent).toContain('Каталог бенчмарков недоступен')
  expect(host.querySelector('details p')?.textContent).toBe('Raw API diagnostic')
})

it('preserves the preset configuration diagnostic when a build is required', async () => {
  const preset = { preset_id: 'preset', revision: 1, name: 'Smoke', description: '', tags: [], cases: ['BM_Smoke'], build_profile: 'benchmark', measurement: { warmup_seconds: 0, repetitions: 1, min_time_seconds: 0.1, flags: [] }, build_if_needed: false, workload: null }
  vi.spyOn(performanceApi, 'listPresets').mockResolvedValue({ items: [preset], total: 1, offset: 0, limit: 20 })
  vi.spyOn(performanceApi, 'getPreset').mockResolvedValue(preset)
  vi.spyOn(performanceApi, 'resolvePreset').mockRejectedValue(new PerformanceApiError('catalog_not_ready', 'Raw configuration diagnostic', 422))
  vi.spyOn(performanceApi, 'buildProfiles').mockResolvedValue({ items: [] })
  await mount(<RunPresets onStarted={vi.fn()} />)
  const select = host.querySelector('select')!
  await act(async () => { select.value = 'preset'; select.dispatchEvent(new Event('change', { bubbles: true })) })
  expect(host.textContent).toContain('Для запуска пресета сначала соберите профиль')
  expect(host.querySelector('details p')?.textContent).toBe('Raw configuration diagnostic')
  expect([...host.querySelectorAll('button')].find((item) => item.textContent === 'Проверить параметры запуска')?.disabled).toBe(true)
})
