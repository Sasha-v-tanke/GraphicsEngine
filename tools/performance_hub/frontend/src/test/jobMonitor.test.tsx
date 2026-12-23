import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, expect, it, vi } from 'vitest'
import { JobMonitor, type JobMonitorView } from '../components/JobMonitor'
import { benchmarkJobs } from './benchmarkFixtures'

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

async function renderMonitor(view: JobMonitorView) {
  await act(async () => root.render(<JobMonitor view={view} />))
}

it('renders each known job state and supplied failure details', async () => {
  await renderMonitor({ state: 'ready', jobs: benchmarkJobs })
  const rows = [...host.querySelectorAll<HTMLTableRowElement>('tbody tr')]
  expect(rows.map((row) => row.querySelector('th')?.textContent)).toEqual(benchmarkJobs.map((job) => job.id))
  expect(rows.map((row) => row.cells[1].textContent)).toEqual([
    'Queued', 'Preparing', 'Building', 'Running', 'Importing',
    'Completed', 'Failed', 'Cancelled', 'Interrupted', 'Unsupported',
  ])
  expect(rows[6].cells[2].textContent).toBe('Benchmark process exited before producing results.')
  expect(host.querySelector('progress, [role="progressbar"]')).toBeNull()
})

it('distinguishes an empty job list from an unavailable runner', async () => {
  await renderMonitor({ state: 'ready', jobs: [] })
  expect(host.textContent).toContain('No benchmark jobs')
  await renderMonitor({ state: 'unavailable', detail: 'Runner unavailable' })
  expect(host.textContent).toContain('Runner unavailable')
  expect(host.textContent).not.toContain('No benchmark jobs')
  expect(host.querySelector('table')).toBeNull()
})

it('labels a retained snapshot during reconnect and updates from the next supplied snapshot', async () => {
  const running = benchmarkJobs[3]
  await renderMonitor({ state: 'reconnecting', jobs: [] })
  expect(host.querySelector('[role="status"]')?.textContent).toContain('Reconnecting')
  expect(host.textContent).not.toContain('No benchmark jobs')

  await renderMonitor({ state: 'reconnecting', jobs: [running] })
  expect(host.querySelector('[role="status"]')?.textContent).toContain('last received status')
  expect(host.querySelector('tbody td')?.textContent).toBe('Running')

  await renderMonitor({ state: 'ready', jobs: [{ ...running, status: 'completed' }] })
  expect(host.querySelector('[role="status"]')).toBeNull()
  expect(host.querySelector('tbody td')?.textContent).toBe('Completed')
})

it('announces a job monitor error and invokes the supplied retry', async () => {
  const retry = vi.fn()
  await renderMonitor({ state: 'error', error: new Error('Unable to fetch jobs'), retry })
  const alert = host.querySelector('[role="alert"]')!
  expect(alert.textContent).toContain('Unable to fetch jobs')
  await act(async () => alert.querySelector('button')!.click())
  expect(retry).toHaveBeenCalledOnce()
})
