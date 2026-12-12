import { ApiError } from './client'

export type Measurement = {
  warmup_seconds: number
  repetitions: number
  min_time_seconds: number
  flags: string[]
}

export type PresetInput = {
  name: string
  description: string
  tags: string[]
  cases: string[]
  build_profile: string
  measurement: Measurement
  build_if_needed: boolean
  workload: string | null
}

export type PresetRevision = { preset_id: string; revision: number }
export type Preset = PresetInput & PresetRevision
export type RunConfig = Omit<PresetInput, 'name' | 'description' | 'tags'> & PresetRevision & {
  schema_version: number
  exact_filter: string
  catalog_version: string
  binary_fingerprint: string
}

type Page<Item> = { items: Item[]; offset: number; limit: number; total: number }
export type JobStatus =
  | 'queued' | 'preparing' | 'building' | 'running' | 'importing'
  | 'completed' | 'failed' | 'cancelled' | 'interrupted' | 'unsupported'
export type Job = { id: string; status: JobStatus; created_at: string }
export type JobsPage = Page<Job> & { available: boolean }

export function jobsEventsUrl(jobId: string) {
  return '/api/v1/jobs/events?' + new URLSearchParams({ job_id: jobId })
}

export class PerformanceApiError extends ApiError {
  constructor(readonly code: string, message: string, status: number) {
    super(message, status)
  }
}

async function request<Result>(path: string, options: RequestInit = {}): Promise<Result> {
  const headers = new Headers(options.headers)
  headers.set('Accept', 'application/json')
  if (options.body) headers.set('Content-Type', 'application/json')
  const response = await fetch('/api/v1' + path, { ...options, headers })
  if (!response.ok) {
    const body: unknown = await response.json().catch(() => null)
    if (body && typeof body === 'object' && 'error' in body && body.error &&
      typeof body.error === 'object' && 'code' in body.error && typeof body.error.code === 'string' &&
      'message' in body.error && typeof body.error.message === 'string') {
      throw new PerformanceApiError(body.error.code, body.error.message, response.status)
    }
    throw new ApiError(`Request failed (${response.status})`, response.status)
  }
  return response.status === 204 ? undefined as Result : response.json()
}

function page(offset: number) {
  return new URLSearchParams({ offset: String(offset), limit: '20' })
}

function jobPath(id: string) { return '/jobs/' + encodeURIComponent(id) }
function presetPath(id: string) { return '/presets/' + encodeURIComponent(id) }
function ifMatch(revision: number) { return { 'If-Match': `"${revision}"` } }

export const performanceApi = {
  listPresets: (offset: number, signal?: AbortSignal) => request<Page<Preset>>('/presets?' + page(offset), { signal }),
  getPreset: (id: string, signal?: AbortSignal) => request<Preset>(presetPath(id), { signal }),
  validatePreset: (input: PresetInput) => request<RunConfig>('/presets/validate', { method: 'POST', body: JSON.stringify(input) }),
  createPreset: (input: PresetInput) => request<Preset>('/presets', { method: 'POST', body: JSON.stringify(input) }),
  updatePreset: ({ preset_id, revision }: PresetRevision, input: PresetInput) =>
    request<Preset>(presetPath(preset_id), { method: 'PUT', headers: ifMatch(revision), body: JSON.stringify(input) }),
  deletePreset: ({ preset_id, revision }: PresetRevision) =>
    request<void>(presetPath(preset_id), { method: 'DELETE', headers: ifMatch(revision) }),
  clonePreset: (id: string) => request<Preset>(presetPath(id) + '/clone', { method: 'POST' }),
  resolvePreset: ({ preset_id, revision }: PresetRevision, signal?: AbortSignal) =>
    request<RunConfig>(presetPath(preset_id) + '/revisions/' + revision + '/resolve', { signal }),
  listJobs: (offset: number, signal?: AbortSignal) => request<JobsPage>('/jobs?' + page(offset), { signal }),
  getJob: (id: string, signal?: AbortSignal) => request<Job>(jobPath(id), { signal }),
  startJob: ({ preset_id, revision }: PresetRevision) =>
    request<Job>('/jobs', { method: 'POST', body: JSON.stringify({ preset_id, revision }) }),
  cancelJob: (id: string) => request<Job>(jobPath(id) + '/cancel', { method: 'POST' }),
}
