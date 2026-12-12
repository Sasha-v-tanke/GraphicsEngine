import { useEffect, useState } from 'react'
import { jobsEventsUrl } from './api/performance'
import { applyJobLog, emptyTail, parseJobLog } from './jobLog'

export function useJobLogs(jobId: string, refresh: () => void) {
  const [tail, setTail] = useState(emptyTail)
  const [connection, setConnection] = useState<'connecting' | 'connected' | 'reconnecting' | 'ended'>('connecting')

  useEffect(() => {
    let stream: EventSource
    let retry: number | undefined
    let stopped = false

    function connect() {
      stream = new EventSource(jobsEventsUrl(jobId))
      const current = stream
      let waitingForReset = true

      current.onerror = () => {
        if (stopped) return
        waitingForReset = true
        setConnection('reconnecting')
        refresh()
        // The browser retries transport interruptions. HTTP failures can close it permanently.
        if (current.readyState === EventSource.CLOSED) retry = window.setTimeout(connect, 3000)
      }
      current.addEventListener('refresh', () => { if (!stopped) refresh() })
      for (const name of ['log_reset', 'log', 'log_end']) {
        current.addEventListener(name, (message: MessageEvent<string>) => {
          if (stopped) return
          const event = parseJobLog(name, message.data, jobId)
          if (!event) return
          if (event.type === 'log_reset' && event.reason === 'reconnect') {
            waitingForReset = false
            setConnection('connected')
          }
          if (waitingForReset) return
          setTail((previous) => applyJobLog(previous, event))
          if (event.type === 'log_end') {
            setConnection('ended')
            stopped = true
            current.close()
            refresh()
          }
        })
      }
    }

    connect()
    return () => {
      stopped = true
      window.clearTimeout(retry)
      stream.close()
    }
  }, [jobId, refresh])

  return { tail, connection }
}
