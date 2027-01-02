import { afterEach, expect, it, vi } from 'vitest'
import fixtures from '../../../backend/contracts/fixtures.json'
import { jobsEventsUrl, performanceApi } from '../api/performance'

afterEach(() => vi.restoreAllMocks())

it('uses the documented versioned preset routes and revision preconditions', async () => {
  const id = '34bacf4e-6f26-4135-9d1d-ac4f4209812e'
  const input = fixtures.preset_create
  const revision = { preset_id: id, revision: 4 }
  const fetcher = vi.spyOn(globalThis, 'fetch').mockImplementation(async (_, options) =>
    options?.method === 'DELETE' ? new Response(null, { status: 204 }) : new Response('{}'))

  await performanceApi.listPresets(20)
  await performanceApi.getPreset(id)
  await performanceApi.validatePreset(input)
  await performanceApi.createPreset(input)
  await performanceApi.updatePreset(revision, input)
  await performanceApi.clonePreset(id)
  await performanceApi.resolvePreset(revision)
  await expect(performanceApi.deletePreset(revision)).resolves.toBeUndefined()
  expect(fetcher.mock.calls.map(([url, options]) => [options?.method ?? 'GET', url])).toEqual([
    ['GET', '/api/v1/presets?offset=20&limit=20'],
    ['GET', `/api/v1/presets/${id}`],
    ['POST', '/api/v1/presets/validate'],
    ['POST', '/api/v1/presets'],
    ['PUT', `/api/v1/presets/${id}`],
    ['POST', `/api/v1/presets/${id}/clone`],
    ['GET', `/api/v1/presets/${id}/revisions/4/resolve`],
    ['DELETE', `/api/v1/presets/${id}`],
  ])
  for (const index of [2, 3, 4]) {
    expect(JSON.parse(fetcher.mock.calls[index][1]?.body as string)).toEqual(input)
  }
  for (const index of [4, 7]) {
    expect(new Headers(fetcher.mock.calls[index][1]?.headers).get('If-Match')).toBe('"4"')
  }
})

it('scopes log subscriptions to the job and uses REST for exact revision, status and cancellation', async () => {
  const id = fixtures.log.job_id
  const fetcher = vi.spyOn(globalThis, 'fetch').mockImplementation(async () => new Response('{}'))
  await performanceApi.listJobs(0)
  await performanceApi.getJob(id)
  await performanceApi.startJob({ preset_id: id, revision: 4 })
  await performanceApi.cancelJob(id)

  expect(jobsEventsUrl(id)).toBe(`/api/v1/jobs/events?job_id=${id}`)
  expect(fetcher.mock.calls.map(([url, options]) => [options?.method ?? 'GET', url])).toEqual([
    ['GET', '/api/v1/jobs?offset=0&limit=20&kind=all'],
    ['GET', `/api/v1/jobs/${id}`],
    ['POST', '/api/v1/jobs'],
    ['POST', `/api/v1/jobs/${id}/cancel`],
  ])
  expect(JSON.parse(fetcher.mock.calls[2][1]?.body as string)).toEqual({ preset_id: id, revision: 4 })
})

it('retains typed API error context', async () => {
  vi.spyOn(globalThis, 'fetch').mockImplementation(async () => new Response(JSON.stringify(fixtures.revision_conflict), { status: 409 }))
  await expect(performanceApi.deletePreset({ preset_id: fixtures.log.job_id, revision: 1 })).rejects.toMatchObject({
    code: 'revision_conflict', status: 409, message: 'Preset revision has changed',
  })
})

it('uses explicit build and published Run routes without adding build options to measurement jobs', async () => {
  const request = vi.spyOn(globalThis, 'fetch').mockImplementation(async () =>
    new Response(JSON.stringify(fixtures.job_completed)))
  const job = await performanceApi.build('benchmark')
  await performanceApi.buildProfiles()
  await performanceApi.catalog('desktop profile')
  await performanceApi.getRun(job.run_id!, 'more/+')
  expect(request.mock.calls.map(([url, options]) => [options?.method ?? 'GET', url])).toEqual([
    ['POST', '/api/v1/builds'],
    ['GET', '/api/v1/build-profiles'],
    ['GET', '/api/v1/catalog?build_profile=desktop+profile'],
    ['GET', `/api/v1/runs/${job.run_id}?case_limit=20&case_cursor=more%2F%2B`],
  ])
  expect(JSON.parse(request.mock.calls[0][1]?.body as string)).toEqual({ build_profile: 'benchmark' })
})

it('retries a transient runner_busy catalog read after a build releases the execution domain', async () => {
  const fetcher = vi.spyOn(globalThis, 'fetch')
    .mockResolvedValueOnce(new Response(JSON.stringify({
      error: { code: 'runner_busy', message: 'Benchmark execution domain is busy' },
    }), { status: 409 }))
    .mockResolvedValueOnce(new Response(JSON.stringify({ items: [] })))
  await expect(performanceApi.buildProfiles()).resolves.toEqual({ items: [] })
  expect(fetcher).toHaveBeenCalledTimes(2)
})


it('uses v2 Run history filters, signed cursors, details and sample routes', async () => {
  const fetcher = vi.spyOn(globalThis, 'fetch').mockImplementation(async () => new Response('{}'))
  const filters = { machine_name: 'mac-studio', git_branch: 'main' }
  await performanceApi.listRunsV2(filters, '-started_at', 'opaque+/=')
  await performanceApi.getRunV2('34bacf4e-6f26-4135-9d1d-ac4f4209812e', {
    caseCursor: 'case+/=', metricCursor: 'metric+/=', aggregateCursor: 'agg+/=', artifactCursor: 'artifact+/=',
  })
  await performanceApi.getCaseSamplesV2('34bacf4e-6f26-4135-9d1d-ac4f4209812e', '["Scene","cpu"]', 'sample+/=')
  const urls = fetcher.mock.calls.map(([url]) => String(url))
  const parsed = new URL(urls[0], 'http://localhost')
  expect(parsed.pathname).toBe('/api/v2/runs')
  expect(JSON.parse(parsed.searchParams.get('filters')!)).toEqual(filters)
  expect(parsed.searchParams.get('cursor')).toBe('opaque+/=')
  expect(urls[1]).toContain('/api/v2/runs/34bacf4e-6f26-4135-9d1d-ac4f4209812e?')
  expect(urls[1]).toContain('case_cursor=case%2B%2F%3D')
  expect(urls[1]).toContain('artifact_cursor=artifact%2B%2F%3D')
  expect(urls[2]).toContain('/api/v2/runs/34bacf4e-6f26-4135-9d1d-ac4f4209812e/cases/%5B%22Scene%22%2C%22cpu%22%5D/samples?')
})
