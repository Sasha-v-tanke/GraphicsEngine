import { act, useState } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, expect, it, vi } from 'vitest'
import { BenchmarkLauncher, type BenchmarkCatalogView } from '../components/BenchmarkLauncher'
import { benchmarkSubsystems } from './benchmarkFixtures'

let host: HTMLDivElement
let root: Root

beforeEach(() => {
  host = document.createElement('div')
  document.body.append(host)
  root = createRoot(host)
})

afterEach(async () => {
  await act(async () => root.unmount())
  host.remove()
})

async function renderCatalog(catalog: BenchmarkCatalogView, query = '') {
  await act(async () => root.render(<BenchmarkLauncher catalog={catalog} query={query} onQueryChange={() => {}} />))
}

function checkbox(label: string) {
  const element = [...host.querySelectorAll('label')].find((element) => element.textContent === label)
  return element?.querySelector('input[type="checkbox"]') as HTMLInputElement | undefined
}

function button(label: string) {
  return [...host.querySelectorAll('button')].find((element) => element.textContent === label)!
}

it('offers native focusable checkboxes and tracks selection at all levels', async () => {
  function Launcher() {
    const [selected, setSelected] = useState<Set<string>>(new Set())
    return <BenchmarkLauncher query="" onQueryChange={() => {}}
      catalog={{ state: 'ready', subsystems: benchmarkSubsystems, selected, onSelectionChange: setSelected }} />
  }

  await act(async () => root.render(<Launcher />))
  const first = checkbox('ECS_Query/64')!
  const benchmark = checkbox('Query entities')!
  const subsystem = checkbox('ECS')!
  expect(benchmark.getAttribute('aria-label')).toBe('Группа Query entities')
  expect(subsystem.getAttribute('aria-label')).toBe('Подсистема ECS')
  first.focus()
  expect(document.activeElement).toBe(first)
  expect(first.tabIndex).toBe(0)
  expect(button('Снять выделение').disabled).toBe(true)

  await act(async () => first.click())
  expect(first.checked).toBe(true)
  expect(benchmark.indeterminate).toBe(true)
  expect(subsystem.indeterminate).toBe(true)
  expect(host.querySelector('output')?.textContent).toBe('Выбрано кейсов: 1 из 3')

  await act(async () => benchmark.click())
  expect(checkbox('ECS_Query/128')?.checked).toBe(true)
  expect(subsystem.checked).toBe(true)
  expect(subsystem.indeterminate).toBe(false)
  expect(checkbox('Math_Multiply/32')?.checked).toBe(false)
  expect(host.querySelector('output')?.textContent).toBe('Выбрано кейсов: 2 из 3')

  await act(async () => button('Выбрать все показанные').click())
  expect(checkbox('Math_Multiply/32')?.checked).toBe(true)
  expect(button('Выбрать все показанные').disabled).toBe(true)

  await act(async () => button('Снять выделение').click())
  expect(first.checked).toBe(false)
  expect(host.querySelector('output')?.textContent).toBe('Выбрано кейсов: 0 из 3')
})

it('filters by full case name and arguments while preserving registered selections outside the filter', async () => {
  const onSelectionChange = vi.fn()
  const catalog = {
    state: 'ready' as const,
    subsystems: benchmarkSubsystems,
    selected: new Set(['matrix-32', 'removed-case']),
    onSelectionChange,
  }
  await renderCatalog(catalog, ' ECS_Query/64  PACKED ')
  expect(checkbox('ECS_Query/64')).toBeDefined()
  expect(checkbox('ECS_Query/128')).toBeUndefined()
  expect(checkbox('Math')).toBeUndefined()
  expect(host.querySelector('output')?.textContent).toBe('Выбрано кейсов: 1 из 3')

  await act(async () => button('Выбрать все показанные').click())
  expect(onSelectionChange).toHaveBeenLastCalledWith(new Set(['matrix-32', 'query-64']))

  await act(async () => checkbox('ECS')!.click())
  expect(onSelectionChange).toHaveBeenLastCalledWith(new Set(['matrix-32', 'query-64']))

  await renderCatalog(catalog, 'no such case')
  expect(host.textContent).toContain('Кейсы не найдены')
  expect(button('Выбрать все показанные').disabled).toBe(true)

  await act(async () => button('Снять выделение').click())
  expect(onSelectionChange).toHaveBeenLastCalledWith(new Set())
})

it('renders an empty catalog without case controls', async () => {
  await renderCatalog({ state: 'ready', subsystems: [], selected: new Set(), onSelectionChange: vi.fn() })
  expect(host.textContent).toContain('Нет зарегистрированных кейсов')
  expect(host.querySelector('input[type="checkbox"], button')).toBeNull()
})

it.each([
  ['unavailable', 'Каталог бенчмарков недоступен'],
  ['not_built', 'Бенчмарки ещё не собраны'],
  ['stale', 'Сборка бенчмарков устарела'],
] as const)('renders %s without permitting case selection', async (state, title) => {
  await renderCatalog({ state, detail: 'Catalog diagnostic' })
  expect(host.textContent).toContain(title)
  expect(host.textContent).toContain('Catalog diagnostic')
  expect(host.querySelector('input[type="checkbox"], button')).toBeNull()
})

it('announces a catalog error and exposes retry as a native button', async () => {
  const retry = vi.fn()
  await renderCatalog({ state: 'error', error: new Error('Catalog request failed'), retry })
  expect(host.querySelector('[role="alert"]')?.textContent).toContain('Catalog request failed')
  const retryButton = button('Повторить')
  retryButton.focus()
  expect(document.activeElement).toBe(retryButton)
  await act(async () => retryButton.click())
  expect(retry).toHaveBeenCalledOnce()
})
