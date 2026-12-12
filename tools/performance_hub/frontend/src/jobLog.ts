const sources = ['configure', 'build', 'benchmark'] as const
const streams = ['stdout', 'stderr'] as const
const terminal = ['completed', 'failed', 'cancelled', 'interrupted', 'unsupported'] as const

type Source = typeof sources[number]
type Stream = typeof streams[number]
type StreamKey = `${Source}/${Stream}`
type Scope = { source: Source; stream: Stream }
type LogEvent =
  | { type: 'log_reset'; reason: 'reconnect' }
  | ({ type: 'log_reset'; reason: 'window_exceeded' | 'source_reset'; offset: number } & Scope)
  | ({ type: 'log'; offset: number; next_offset: number; text: string } & Scope)
  | { type: 'log_end'; skipped: boolean }

type Tail = {
  streams: Partial<Record<StreamKey, { nextOffset: number; text: string }>>
  reset: boolean
  truncated: boolean
  ended: boolean
}

export const emptyTail: Tail = { streams: {}, reset: false, truncated: false, ended: false }
export const maxStreamLength = 64 * 1024

function hasValue<Choice extends string>(choices: readonly Choice[], value: unknown): value is Choice {
  return typeof value === 'string' && choices.includes(value as Choice)
}

function isOffset(value: unknown): value is number {
  return typeof value === 'number' && Number.isSafeInteger(value) && value >= 0
}

export function parseJobLog(name: string, raw: string, jobId: string): LogEvent | undefined {
  try {
    const payload: unknown = JSON.parse(raw)
    if (!payload || typeof payload !== 'object' || !('type' in payload) ||
      payload.type !== name || !('job_id' in payload) || payload.job_id !== jobId) return

    if (name === 'log_end' && 'status' in payload && hasValue(terminal, payload.status) &&
      'skipped' in payload && typeof payload.skipped === 'boolean') return { type: 'log_end', skipped: payload.skipped }

    if (name === 'log_reset' && 'reason' in payload && payload.reason === 'reconnect') {
      return { type: 'log_reset', reason: 'reconnect' }
    }
    if (!('source' in payload) || !hasValue(sources, payload.source) ||
      !('stream' in payload) || !hasValue(streams, payload.stream) ||
      !('offset' in payload) || !isOffset(payload.offset)) return

    const { source, stream, offset } = payload
    if (name === 'log_reset' && 'reason' in payload &&
      (payload.reason === 'window_exceeded' || payload.reason === 'source_reset')) {
      return { type: 'log_reset', reason: payload.reason, source, stream, offset }
    }
    if (name === 'log' && 'next_offset' in payload && isOffset(payload.next_offset) &&
      payload.next_offset > offset && 'text' in payload && typeof payload.text === 'string') {
      return { type: 'log', source, stream, offset, next_offset: payload.next_offset, text: payload.text }
    }
  } catch {
    // Ignore malformed frames without changing the authoritative REST status.
  }
}

export function applyJobLog(tail: Tail, event: LogEvent): Tail {
  if (event.type === 'log_end') return { ...tail, truncated: tail.truncated || event.skipped, ended: true }
  if (event.type === 'log_reset' && event.reason === 'reconnect') return { ...emptyTail, reset: true }
  if (!tail.reset || tail.ended) return tail

  const key: StreamKey = `${event.source}/${event.stream}`
  if (event.type === 'log_reset') {
    return { ...tail, truncated: true, streams: { ...tail.streams, [key]: { nextOffset: event.offset, text: '' } } }
  }

  const previous = tail.streams[key]
  const continuous = (previous?.nextOffset ?? 0) === event.offset
  const text = (continuous ? previous?.text ?? '' : '') + event.text
  return {
    ...tail,
    truncated: tail.truncated || !continuous || text.length > maxStreamLength,
    streams: { ...tail.streams, [key]: { nextOffset: event.next_offset, text: text.slice(-maxStreamLength) } },
  }
}
