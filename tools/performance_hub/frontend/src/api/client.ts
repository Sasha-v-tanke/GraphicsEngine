export type ServiceHealth = {
  status: 'ok' | 'degraded'
  version?: string
  detail: string
}

export class ApiError extends Error {
  constructor(message: string, readonly status?: number) {
    super(message)
    this.name = 'ApiError'
  }
}

export interface PerformanceHubApi {
  health(signal?: AbortSignal): Promise<ServiceHealth>
}

function isHealth(value: unknown): value is ServiceHealth {
  if (typeof value !== 'object' || value === null || !('status' in value)) return false
  return (value.status === 'ok' || value.status === 'degraded')
    && (!('version' in value) || typeof value.version === 'string')
    && 'detail' in value && typeof value.detail === 'string'
}

export function createApi(baseUrl = ''): PerformanceHubApi {
  return {
    async health(signal) {
      const response = await fetch(`${baseUrl}/health`, { headers: { Accept: 'application/json' }, signal })
      if (!response.ok) throw new ApiError(`Не удалось проверить состояние сервера (${response.status})`, response.status)
      const payload: unknown = await response.json()
      if (!isHealth(payload)) throw new ApiError('Ответ о состоянии сервера не соответствует формату API')
      return payload
    },
  }
}
