import { performanceApi, type PresetRevision } from './api/performance'

const storageKey = 'performance-hub.job-launches'
const maxLaunches = 20

type Launch = PresetRevision & { jobId: string }

function launches(): Launch[] {
  try {
    const stored: unknown = JSON.parse(sessionStorage.getItem(storageKey) ?? '[]')
    if (!Array.isArray(stored)) return []
    return stored.filter((value): value is Launch => value &&
      typeof value.jobId === 'string' && typeof value.preset_id === 'string' &&
      Number.isSafeInteger(value.revision) && value.revision > 0).slice(0, maxLaunches)
  } catch {
    return []
  }
}

export function launchedRevision(jobId: string): PresetRevision | undefined {
  return launches().find((entry) => entry.jobId === jobId)
}

export async function launchJob({ preset_id, revision }: PresetRevision) {
  const job = await performanceApi.startJob({ preset_id, revision })
  try {
    const recent = [{ jobId: job.id, preset_id, revision }, ...launches()].slice(0, maxLaunches)
    sessionStorage.setItem(storageKey, JSON.stringify(recent))
  } catch {
    // The launch succeeded even if the browser disallows session storage.
  }
  return job
}
