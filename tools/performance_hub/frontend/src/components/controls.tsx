import { useId, useMemo } from 'react'

export function SearchField({ value, onChange, label = 'Search' }: { value: string; onChange(value: string): void; label?: string }) {
  const id = useId()
  return <label htmlFor={id} className="control"><span>{label}</span><input id={id} type="search" value={value} onChange={(event) => onChange(event.target.value)} /></label>
}

export function DateRangePicker({ value, onChange }: { value: string; onChange(value: string): void }) {
  const id = useId()
  return <label htmlFor={id} className="control"><span>Период</span><select id={id} value={value} onChange={(event) => onChange(event.target.value)}><option value="7d">Последние 7 дней</option><option value="30d">Последние 30 дней</option><option value="all">За всё время</option></select></label>
}

export function Pagination({ page, pageCount, onPage }: { page: number; pageCount: number; onPage(page: number): void }) {
  return <nav aria-label="Навигация по страницам" className="pagination"><button type="button" disabled={page === 1} onClick={() => onPage(page - 1)}>Назад</button><span>Страница {page} из {pageCount}</span><button type="button" disabled={page === pageCount} onClick={() => onPage(page + 1)}>Вперёд</button></nav>
}

export type TreeItem = { id: string; label: string; groupLabel?: string; children?: TreeItem[] }

export function CheckboxTree({ items, selected, onChange, showBulkAction = true }: {
  items: TreeItem[]
  selected: ReadonlySet<string>
  onChange(selected: Set<string>): void
  showBulkAction?: boolean
}) {
  const allLeaves = useMemo(() => items.flatMap(leaves), [items])
  const allSelected = allLeaves.length > 0 && allLeaves.every((item) => selected.has(item.id))
  const toggleAll = () => onChange(allSelected ? new Set() : new Set(allLeaves.map((item) => item.id)))
  return <section aria-label="Дерево выбора" className="tree">{showBulkAction && <button type="button" disabled={allLeaves.length === 0} onClick={toggleAll}>{allSelected ? 'Снять выделение' : 'Выбрать все'}</button>}<ul>{items.map((item) => <TreeNode item={item} key={item.id} selected={selected} onChange={onChange} />)}</ul></section>
}

function leaves(item: TreeItem): TreeItem[] { return item.children ? item.children.flatMap(leaves) : [item] }

function TreeNode({ item, selected, onChange }: { item: TreeItem; selected: ReadonlySet<string>; onChange(selected: Set<string>): void }) {
  if (item.children) {
    const descendants = item.children.flatMap(leaves)
    const count = descendants.filter((child) => selected.has(child.id)).length
    const toggle = () => {
      const next = new Set(selected)
      for (const child of descendants) {
        if (count === descendants.length) next.delete(child.id)
        else next.add(child.id)
      }
      onChange(next)
    }
    return <li><label><input type="checkbox" aria-label={item.groupLabel} checked={descendants.length > 0 && count === descendants.length} ref={(input) => { if (input) input.indeterminate = count > 0 && count < descendants.length }} onChange={toggle} />{item.label}</label><ul>{item.children.map((child) => <TreeNode key={child.id} item={child} selected={selected} onChange={onChange} />)}</ul></li>
  }
  return <li><label><input type="checkbox" checked={selected.has(item.id)} onChange={() => { const next = new Set(selected); if (next.has(item.id)) next.delete(item.id); else next.add(item.id); onChange(next) }} />{item.label}</label></li>
}
