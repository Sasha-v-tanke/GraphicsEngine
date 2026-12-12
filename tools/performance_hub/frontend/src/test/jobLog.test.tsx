import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { expect, it, vi } from 'vitest'
import fixtures from '../../../backend/contracts/fixtures.json'
import { applyJobLog, emptyTail, maxStreamLength, parseJobLog } from '../jobLog'
import { useJobLogs } from '../useJobLogs'

const id = fixtures.log.job_id
const reconnect = parseJobLog('log_reset', JSON.stringify(fixtures.log_reset), id)!
const first = parseJobLog('log', JSON.stringify(fixtures.log), id)!
const scopedReset = parseJobLog('log_reset', JSON.stringify(fixtures.log_window_exceeded), id)!
const end = parseJobLog('log_end', JSON.stringify(fixtures.log_end), id)!

it('uses byte offsets and keeps independent stream tails during a scoped reset', () => {
  const next = parseJobLog('log', JSON.stringify({ ...fixtures.log, offset: 6, next_offset: 8, text: 'x\n' }), id)!
  const stderr = parseJobLog('log', JSON.stringify({ ...fixtures.log, stream: 'stderr' }), id)!
  let tail = [reconnect, first, next, stderr].reduce(applyJobLog, emptyTail)
  expect(tail.streams['benchmark/stdout']).toEqual({ text: 'café\nx\n', nextOffset: 8 })
  expect(tail.truncated).toBe(false)
  tail = applyJobLog(tail, scopedReset)
  expect(tail.streams['benchmark/stdout']).toEqual({ text: '', nextOffset: 65536 })
  expect(tail.streams['benchmark/stderr']?.text).toBe('café\n')
  expect(tail.truncated).toBe(true)
})

it('rejects foreign, malformed, mismatched and backwards frames', () => {
  expect(parseJobLog('log', JSON.stringify(fixtures.log), 'some-other-job')).toBeUndefined()
  expect(parseJobLog('log_reset', JSON.stringify(fixtures.log), id)).toBeUndefined()
  expect(parseJobLog('log', JSON.stringify({ ...fixtures.log, next_offset: 0 }), id)).toBeUndefined()
  expect(parseJobLog('log', '{', id)).toBeUndefined()
})

it('replaces history on reconnect, marks discontinuity and bounds retained projected text', () => {
  const text = 'x'.repeat(maxStreamLength + 12)
  const gap = parseJobLog('log', JSON.stringify({ ...fixtures.log, offset: 42, next_offset: 43, text }), id)!
  let tail = [reconnect, first, gap].reduce(applyJobLog, emptyTail)
  expect(tail.streams['benchmark/stdout']?.text).toBe('x'.repeat(maxStreamLength))
  expect(tail.truncated).toBe(true)
  tail = applyJobLog(tail, reconnect)
  expect(tail.streams).toEqual({})
  expect(tail.truncated).toBe(false)
  tail = applyJobLog(tail, end)
  expect(tail.ended).toBe(true)
  expect(tail.truncated).toBe(true)
})

it('ignores EOF as completion, applies a fresh reset, and closes only on log_end', async () => {
  class TestEventSource extends EventTarget {
    static readonly CLOSED = 2
    static latest: TestEventSource
    readonly close = vi.fn()
    readyState = 1
    onerror?: () => void
    constructor(readonly url: string) {
      super()
      TestEventSource.latest = this
    }
    send(name: string, payload: object) {
      this.dispatchEvent(new MessageEvent(name, { data: JSON.stringify(payload) }))
    }
  }

  vi.stubGlobal('EventSource', TestEventSource)
  const refresh = vi.fn()
  const host = document.createElement('div')
  const root = createRoot(host)
  function Harness({ status }: { status: string }) {
    const { connection, tail } = useJobLogs(id, refresh)
    return <output>{status} | {connection} | {tail.streams['benchmark/stdout']?.text}</output>
  }

  try {
    await act(async () => root.render(<Harness status="running" />))
    const stream = TestEventSource.latest
    expect(stream.url).toContain(`job_id=${id}`)
    await act(async () => {
      stream.send('refresh', fixtures.refresh)
      stream.send('log_reset', fixtures.log_reset)
      stream.send('log', fixtures.log)
    })
    expect(refresh).toHaveBeenCalledOnce()
    expect(host.textContent).toContain('running | connected | café')
    await act(async () => root.render(<Harness status="completed" />))
    expect(stream.close).not.toHaveBeenCalled()

    await act(async () => stream.onerror?.())
    expect(host.textContent).toContain('completed | reconnecting | café')
    expect(stream.close).not.toHaveBeenCalled()
    await act(async () => {
      stream.send('log', fixtures.log)
      stream.send('log_reset', fixtures.log_reset)
      stream.send('log', { ...fixtures.log, text: 'fresh' })
      stream.send('log_end', fixtures.log_end)
    })
    expect(host.textContent).toBe('completed | ended | fresh')
    expect(stream.close).toHaveBeenCalledOnce()
  } finally {
    await act(async () => root.unmount())
    vi.unstubAllGlobals()
  }
})
