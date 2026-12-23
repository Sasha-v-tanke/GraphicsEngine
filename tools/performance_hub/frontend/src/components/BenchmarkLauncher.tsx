import { CheckboxTree, SearchField, type TreeItem } from './controls'
import { EmptyState, ErrorState, Notice } from './states'

type BenchmarkCase = {
  id: string
  name: string
  arguments?: string
}

export type BenchmarkSubsystem = {
  name: string
  benchmarks: readonly {
    name: string
    cases: readonly BenchmarkCase[]
  }[]
}

export type BenchmarkCatalogView =
  | {
    state: 'ready'
    subsystems: readonly BenchmarkSubsystem[]
    selected: ReadonlySet<string>
    onSelectionChange(selected: Set<string>): void
  }
  | { state: 'loading' }
  | { state: 'unavailable' | 'not_built' | 'stale'; detail: string }
  | { state: 'error'; error: Error; retry?: () => void }

const unavailableTitles = {
  unavailable: 'Каталог бенчмарков недоступен',
  not_built: 'Бенчмарки ещё не собраны',
  stale: 'Сборка бенчмарков устарела',
}

export function BenchmarkLauncher({ catalog, query, onQueryChange }: {
  catalog: BenchmarkCatalogView
  query: string
  onQueryChange(query: string): void
}) {
  return <section aria-label="Запуск бенчмарков">
    <SearchField value={query} onChange={onQueryChange} label="Поиск по каталогу бенчмарков" />
    {catalog.state === 'ready'
      ? <BenchmarkSelection catalog={catalog} query={query} />
      : catalog.state === 'error'
        ? <ErrorState error={catalog.error} retry={catalog.retry} />
        : catalog.state === 'loading' ? null : <EmptyState title={unavailableTitles[catalog.state]} detail={catalog.detail} />}
  </section>
}

function BenchmarkSelection({ catalog, query }: {
  catalog: Extract<BenchmarkCatalogView, { state: 'ready' }>
  query: string
}) {
  const { subsystems, onSelectionChange } = catalog
  const cases = subsystems.flatMap((subsystem) => subsystem.benchmarks.flatMap((benchmark) => benchmark.cases))
  if (cases.length === 0) {
    return <EmptyState title="Нет зарегистрированных кейсов" detail="Каталог пуст." />
  }

  const selected = new Set(cases.filter((item) => catalog.selected.has(item.id)).map((item) => item.id))
  const terms = query.toLowerCase().trim().split(/\s+/).filter(Boolean)
  const visibleIds: string[] = []
  const items: TreeItem[] = []

  for (const subsystem of subsystems) {
    const benchmarks: TreeItem[] = []
    for (const benchmark of subsystem.benchmarks) {
      const matches: TreeItem[] = []
      for (const item of benchmark.cases) {
        const searchable = `${item.name} ${item.arguments ?? ''}`.toLowerCase()
        if (terms.every((term) => searchable.includes(term))) {
          visibleIds.push(item.id)
          matches.push({ id: item.id, label: item.name })
        }
      }
      if (matches.length > 0) benchmarks.push({ id: benchmark.name, label: benchmark.name, groupLabel: `Группа ${benchmark.name}`, children: matches })
    }
    if (benchmarks.length > 0) items.push({ id: subsystem.name, label: subsystem.name, groupLabel: `Подсистема ${subsystem.name}`, children: benchmarks })
  }

  return <>
    <div className="benchmark-selection">
      <button type="button" disabled={visibleIds.every((id) => selected.has(id))}
        onClick={() => onSelectionChange(new Set([...selected, ...visibleIds]))}>Выбрать все показанные</button>
      <button type="button" disabled={selected.size === 0}
        onClick={() => onSelectionChange(new Set())}>Снять выделение</button>
      <output>Выбрано кейсов: {selected.size} из {cases.length}</output>
    </div>
    {visibleIds.length > 0
      ? <CheckboxTree items={items} selected={selected} onChange={onSelectionChange} showBulkAction={false} />
      : <EmptyState title="Кейсы не найдены" detail="Измените поисковый запрос." />}
    {terms.length > 0 && visibleIds.length > 0 &&
      <Notice>Выбор группы применяется к кейсам, видимым в результатах поиска.</Notice>}
  </>
}
