import { useCallback, useEffect, useRef, useState } from 'react'

type Snapshot<Value> = { value?: Value; error?: Error }

export function useResource<Value>(
  load: (signal: AbortSignal) => Promise<Value>,
  pollMs?: number,
) {
  const [snapshot, setSnapshot] = useState<Snapshot<Value> & { load: typeof load }>()
  const refreshRequest = useRef<() => void>(() => {})
  const refresh = useCallback(() => refreshRequest.current(), [])

  useEffect(() => {
    const controller = new AbortController()
    let pending = false
    let refreshQueued = false
    const read = async () => {
      if (pending) {
        refreshQueued = true
        return
      }
      pending = true
      try {
        const value = await load(controller.signal)
        if (!controller.signal.aborted) setSnapshot({ value, load })
      } catch (reason) {
        if (!controller.signal.aborted) {
          const error = reason instanceof Error ? reason : new Error(String(reason))
          setSnapshot((previous) => ({ value: previous?.load === load ? previous.value : undefined, error, load }))
        }
      } finally {
        pending = false
        if (refreshQueued && !controller.signal.aborted) {
          refreshQueued = false
          void read()
        }
      }
    }
    refreshRequest.current = () => void read()
    void read()
    const interval = pollMs === undefined ? undefined : window.setInterval(() => {
      if (!pending) void read()
    }, pollMs)

    return () => {
      controller.abort()
      window.clearInterval(interval)
      refreshRequest.current = () => {}
    }
  }, [load, pollMs])

  const current = snapshot?.load === load ? snapshot : undefined
  return { value: current?.value, error: current?.error, loading: !current, refresh }
}
