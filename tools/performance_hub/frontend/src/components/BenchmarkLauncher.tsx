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
  unavailable: 'Benchmark catalog unavailable',
  not_built: 'Benchmark build not found',
  stale: 'Benchmark catalog is stale',
}

export function BenchmarkLauncher({ catalog, query, onQueryChange }: {
  catalog: BenchmarkCatalogView
  query: string
  onQueryChange(query: string): void
}) {
  return <section aria-label="Benchmark launcher">
    <SearchField value={query} onChange={onQueryChange} label="Search benchmark catalog" />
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
    return <EmptyState title="No registered benchmark cases" detail="The current catalog is empty." />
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
      if (matches.length > 0) benchmarks.push({ id: benchmark.name, label: benchmark.name, groupLabel: `${benchmark.name} group`, children: matches })
    }
    if (benchmarks.length > 0) items.push({ id: subsystem.name, label: subsystem.name, groupLabel: `${subsystem.name} subsystem`, children: benchmarks })
  }

  return <>
    <div className="benchmark-selection">
      <button type="button" disabled={visibleIds.every((id) => selected.has(id))}
        onClick={() => onSelectionChange(new Set([...selected, ...visibleIds]))}>Select all shown</button>
      <button type="button" disabled={selected.size === 0}
        onClick={() => onSelectionChange(new Set())}>Select none</button>
      <output>{selected.size} of {cases.length} cases selected</output>
    </div>
    {visibleIds.length > 0
      ? <CheckboxTree items={items} selected={selected} onChange={onSelectionChange} showBulkAction={false} />
      : <EmptyState title="No matching benchmark cases" detail="Change the search to find other registered cases." />}
    {terms.length > 0 && visibleIds.length > 0 &&
      <Notice>Group checkboxes apply to the cases shown by the search.</Notice>}
  </>
}
