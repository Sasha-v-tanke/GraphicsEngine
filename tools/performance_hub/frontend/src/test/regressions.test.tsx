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
import { CompareHandoff, Runs } from '../components/Runs'
import { App } from '../main'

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

it('paginates saved Runs using the opaque cursor returned by the v2 API', async () => {
  const request = vi.spyOn(performanceApi, 'listRunsV2').mockImplementation(async (_filters, _sort, cursor) => ({
    items: [], next_cursor: cursor ? null : 'cursor+/=',
  }))
  await mount(<Runs id="" search="" />)
  const next = [...host.querySelectorAll('button')].find((item) => item.textContent === 'Следующая страница')!
  await act(async () => next.click())
  await act(async () => root.render(<Runs id="" search={window.location.search} />))
  expect(request.mock.calls.map(([, sort, cursor]) => [sort, cursor])).toEqual([
    ['-started_at', null], ['-started_at', 'cursor+/='],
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


it('shows ordered Compare handoff IDs without calculating numeric results', async () => {
  const first = 'bc8e9ca9-597d-4c7c-a04b-c5dd851d6827'
  const second = '34bacf4e-6f26-4135-9d1d-ac4f4209812e'
  await mount(<CompareHandoff search={'?runId=' + first + '&runId=' + second} />)
  expect([...host.querySelectorAll('ol li')].map((item) => item.textContent)).toEqual([first, second])
  expect(host.textContent).toContain('Числовые результаты здесь не вычисляются')
})


it('restores date and branch filters from the URL without starting a benchmark job', async () => {
  const filters = {
    started_at: { from: '2026-12-27T00:00:00.000000Z', to: '2027-01-02T23:59:59.999999Z' },
    git_branch: 'main',
  }
  const search = '?filters=' + encodeURIComponent(JSON.stringify(filters))
  window.history.replaceState({}, '', '/runs' + search)
  const list = vi.spyOn(performanceApi, 'listRunsV2').mockResolvedValue({ items: [], next_cursor: null })
  const build = vi.spyOn(performanceApi, 'build')
  const start = vi.spyOn(performanceApi, 'startJob')
  await mount(<Runs id="" search={search} />)
  expect(list).toHaveBeenCalledWith(filters, '-started_at', null, expect.any(AbortSignal))
  await act(async () => root.unmount())
  await mount(<Runs id="" search={window.location.search} />)
  expect(list).toHaveBeenLastCalledWith(filters, '-started_at', null, expect.any(AbortSignal))
  expect(build).not.toHaveBeenCalled()
  expect(start).not.toHaveBeenCalled()
})


function runSummary(run_id: string) {
  return {
    run_id, job_id: null, source: 'runner', status: 'completed' as const, created_at: null,
    started_at: '2027-01-01T00:00:00Z', ended_at: null, preset_id: null, revision: null,
    git_branch: 'main', git_revision: 'abc', git_dirty: false, build_profile: 'benchmark',
    machine_name: 'mac', os: 'macOS', architecture: 'arm64', compiler: 'clang', cpu: 'Apple',
    gpu: null, tags: null, case_count: 0,
  }
}

async function settleApp() {
  await act(async () => {})
}

async function navigateHistory(direction: 'back' | 'forward') {
  await act(async () => {
    const changed = new Promise<void>((resolve) => {
      window.addEventListener('popstate', () => resolve(), { once: true })
    })
    window.history[direction]()
    await Promise.race([changed, new Promise<void>((resolve) => window.setTimeout(resolve, 100))])
  })
}

it('preserves ordered Run selection through deselect, reselect, filters, pages, Compare, browser history and reload', async () => {
  const first = 'bc8e9ca9-597d-4c7c-a04b-c5dd851d6827'
  const second = '34bacf4e-6f26-4135-9d1d-ac4f4209812e'
  const third = 'f7a10f55-1f30-4c84-9d85-21ed6b77d8a1'
  window.history.replaceState({}, '', '/runs')
  const list = vi.spyOn(performanceApi, 'listRunsV2').mockImplementation(async (_filters, _sort, cursor) => ({
    items: cursor ? [runSummary(third)] : [runSummary(first), runSummary(second)],
    next_cursor: cursor ? null : 'cursor-page-two',
  }))
  const api: PerformanceHubApi = {
    health: vi.fn().mockResolvedValue({ status: 'ok', version: '0.1.0', detail: 'Storage available' }),
  }
  await mount(<App api={api} />)

  const choose = async (id: string) => {
    const checkbox = host.querySelector(`input[aria-label="Выбрать запуск ${id}"]`) as HTMLInputElement
    expect(checkbox).toBeTruthy()
    await act(async () => checkbox.click())
  }
  await choose(first)
  await choose(second)
  await choose(first)
  expect(new URLSearchParams(window.location.search).getAll('runId')).toEqual([second])
  await choose(first)
  expect(new URLSearchParams(window.location.search).getAll('runId')).toEqual([second, first])

  const branch = [...host.querySelectorAll('label')].find((label) => label.textContent?.startsWith('Git branch'))?.querySelector('input')
  expect(branch).toBeTruthy()
  await act(async () => {
    const setter = Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set
    setter?.call(branch, 'feature/selected')
    branch?.dispatchEvent(new Event('input', { bubbles: true }))
  })
  const apply = [...host.querySelectorAll('button')].find((button) => button.textContent === 'Применить фильтры') as HTMLButtonElement
  await act(async () => apply.click())
  expect(new URLSearchParams(window.location.search).getAll('runId')).toEqual([second, first])
  expect(list).toHaveBeenCalledWith({ git_branch: 'feature/selected' }, '-started_at', null, expect.any(AbortSignal))

  const next = [...host.querySelectorAll('button')].find((button) => button.textContent === 'Следующая страница') as HTMLButtonElement
  await act(async () => next.click())
  expect(list).toHaveBeenLastCalledWith({ git_branch: 'feature/selected' }, '-started_at', 'cursor-page-two', expect.any(AbortSignal))
  await choose(third)
  const selectedIds = [second, first, third]
  expect(new URLSearchParams(window.location.search).getAll('runId')).toEqual(selectedIds)
  expect(host.textContent).toContain('Выбрано запусков: 3')

  const compare = [...host.querySelectorAll('button')].find((button) => button.textContent === 'Сравнить выбранные') as HTMLButtonElement
  await act(async () => compare.click())
  expect(window.location.pathname).toBe('/compare')
  expect([...host.querySelectorAll('ol li')].map((item) => item.textContent)).toEqual(selectedIds)

  await navigateHistory('back')
  expect(window.location.pathname).toBe('/runs')
  expect(new URLSearchParams(window.location.search).get('filters')).toBe(JSON.stringify({ git_branch: 'feature/selected' }))
  expect(new URLSearchParams(window.location.search).getAll('runId')).toEqual(selectedIds)

  await act(async () => root.unmount())
  await mount(<App api={api} />)
  expect(window.location.pathname).toBe('/runs')
  expect(new URLSearchParams(window.location.search).getAll('runId')).toEqual(selectedIds)
  expect((host.querySelector('input[aria-label="Выбрать запуск ' + third + '"]') as HTMLInputElement).checked).toBe(true)
  expect(list).toHaveBeenLastCalledWith({ git_branch: 'feature/selected' }, '-started_at', 'cursor-page-two', expect.any(AbortSignal))

  await navigateHistory('forward')
  expect(window.location.pathname).toBe('/compare')
  expect([...host.querySelectorAll('ol li')].map((item) => item.textContent)).toEqual(selectedIds)
})

it.each([
  ['started_at.from number', { started_at: { from: 123 } }],
  ['started_at.to object', { started_at: { to: { date: '2027-01-02' } } }],
  ['started_at array', { started_at: [] }],
  ['started_at reversed range', { started_at: { from: '2027-01-03T00:00:00Z', to: '2027-01-02T00:00:00Z' } }],
  ['started_at impossible day', { started_at: { from: '2027-02-31T00:00:00Z' } }],
  ['started_at non-leap February 29', { started_at: { from: '2027-02-29T00:00:00Z' } }],
  ['started_at invalid hour', { started_at: { from: '2027-01-02T24:00:00Z' } }],
  ['started_at invalid timezone hour', { started_at: { from: '2027-01-02T00:00:00+24:00' } }],
  ['started_at invalid timezone minute', { started_at: { from: '2027-01-02T00:00:00+01:60' } }],
  ['started_at below Python UTC minimum after offset normalization', {
    started_at: { from: '0001-01-01T00:00:00+23:00' },
  }],
  ['started_at above Python UTC maximum after offset normalization', {
    started_at: { to: '9999-12-31T23:59:59-23:00' },
  }],
  ['started_at reversed within one millisecond', {
    started_at: {
      from: '2027-01-02T00:00:00.999999Z',
      to: '2027-01-02T00:00:00.999000Z',
    },
  }],
  ['status wrong type', { status: 7 }],
  ['unknown status', { status: 'running' }],
  ['source wrong type', { source: 12 }],
  ['preset_id wrong type', { preset_id: null }],
  ['preset_revision wrong type', { preset_revision: '2' }],
  ['preset_revision without preset_id', { preset_revision: 2 }],
  ['preset_id invalid UUID', { preset_id: 'not-a-uuid' }],
  ['case malformed JSON', { case: '{broken' }],
  ['case wrong tuple', { case: '[1,"cpu"]' }],
  ['git_branch wrong type', { git_branch: false }],
  ['git_revision wrong type', { git_revision: [] }],
  ['git_dirty wrong type', { git_dirty: 'false' }],
  ['build_profile wrong type', { build_profile: {} }],
  ['machine_name wrong type', { machine_name: 256 }],
  ['machine_name oversized', { machine_name: 'x'.repeat(257) }],
  ['case noncanonical JSON', { case: '[ 1, 2 ]' }],
])('safely rejects malformed URL filter: %s', async (_label, filters) => {
  const search = '?filters=' + encodeURIComponent(JSON.stringify(filters))
  window.history.replaceState({}, '', '/runs' + search)
  const list = vi.spyOn(performanceApi, 'listRunsV2').mockResolvedValue({ items: [], next_cursor: null })
  const api: PerformanceHubApi = {
    health: vi.fn().mockResolvedValue({ status: 'ok', version: '0.1.0', detail: 'Storage available' }),
  }
  await mount(<App api={api} />)
  await settleApp()
  expect(host.querySelector('[role="alert"]')?.textContent).toContain('Некорректные фильтры в адресе')
  expect(list).toHaveBeenCalledWith({}, '-started_at', null, expect.any(AbortSignal))
  expect(host.querySelector('input[type="date"]')).toBeTruthy()
})

it('preserves the exact 256-character machine_name filter boundary', async () => {
  const machineName = 'x'.repeat(256)
  const filters = { machine_name: machineName }
  const search = '?filters=' + encodeURIComponent(JSON.stringify(filters))
  window.history.replaceState({}, '', '/runs' + search)
  const list = vi.spyOn(performanceApi, 'listRunsV2').mockResolvedValue({ items: [], next_cursor: null })
  const api: PerformanceHubApi = {
    health: vi.fn().mockResolvedValue({ status: 'ok', version: '0.1.0', detail: 'Storage available' }),
  }
  await mount(<App api={api} />)
  await settleApp()
  expect(host.querySelector('[role="alert"]')).toBeNull()
  expect(list).toHaveBeenCalledWith(filters, '-started_at', null, expect.any(AbortSignal))
})


it('accepts a valid leap day and equal microsecond instants across timezone offsets', async () => {
  const filters = {
    started_at: {
      from: '2028-02-29T00:00:00.1234569+01:30',
      to: '2028-02-28T22:30:00.123456Z',
    },
  }
  const search = '?filters=' + encodeURIComponent(JSON.stringify(filters))
  window.history.replaceState({}, '', '/runs' + search)
  const list = vi.spyOn(performanceApi, 'listRunsV2').mockResolvedValue({ items: [], next_cursor: null })
  const api: PerformanceHubApi = {
    health: vi.fn().mockResolvedValue({ status: 'ok', version: '0.1.0', detail: 'Storage available' }),
  }
  await mount(<App api={api} />)
  await settleApp()
  expect(host.querySelector('[role="alert"]')).toBeNull()
  expect(list).toHaveBeenCalledWith(filters, '-started_at', null, expect.any(AbortSignal))
})


it('accepts exact Python datetime UTC boundaries when timezone offsets normalize to them', async () => {
  const filters = {
    started_at: {
      from: '0001-01-01T01:00:00+01:00',
      to: '9999-12-31T22:59:59.999999-01:00',
    },
  }
  const search = '?filters=' + encodeURIComponent(JSON.stringify(filters))
  window.history.replaceState({}, '', '/runs' + search)
  const list = vi.spyOn(performanceApi, 'listRunsV2').mockResolvedValue({ items: [], next_cursor: null })
  const api: PerformanceHubApi = {
    health: vi.fn().mockResolvedValue({ status: 'ok', version: '0.1.0', detail: 'Storage available' }),
  }
  await mount(<App api={api} />)
  await settleApp()
  expect(host.querySelector('[role="alert"]')).toBeNull()
  expect(list).toHaveBeenCalledWith(filters, '-started_at', null, expect.any(AbortSignal))
})
