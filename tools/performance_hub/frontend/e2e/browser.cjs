const assert = require('node:assert/strict')
const http = require('node:http')
const fs = require('node:fs')
const { spawn, execFileSync } = require('node:child_process')
const { createHash } = require('node:crypto')
const { resolve, join } = require('node:path')
const { StringDecoder } = require('node:string_decoder')
const { tmpdir } = require('node:os')
const { once } = require('node:events')
const { chromium, webkit } = require(process.env.HUB_E2E_PLAYWRIGHT ?? 'playwright-core')

const root = resolve(__dirname, '../../../..')
const python = process.env.HUB_E2E_PYTHON ?? 'python3'
const native = process.env.HUB_E2E_NATIVE
const upstream = 'http://127.0.0.1:18079'
const base = 'http://127.0.0.1:18080'
const streams = new Map()
const connections = []
const pageErrors = []
const axe = process.env.HUB_E2E_AXE
const cases = ['BM_Smoke', 'BM_LoggingRuntimeDisabledCategory']
const buildDir = join(root, 'cmake-build-benchmark')
const offlineReport = join(root, 'benchmarks/result/latest.json')
const dataRoot = fs.mkdtempSync(join(tmpdir(), 'performance-hub-browser-'))
const releaseImport = join(dataRoot, 'release-import')
const gatedImporter = join(dataRoot, 'gated-importer')
let backend
let log
const git = (...args) => execFileSync('git', args, { cwd: root, encoding: 'utf8' }).trim()
const head = git('rev-parse', 'HEAD')
const sha256 = (file) => createHash('sha256').update(fs.readFileSync(file)).digest('hex')
const reportContext = (path) => JSON.parse(fs.readFileSync(path, 'utf8')).context

const proxy = http.createServer((request, response) => {
  const events = request.url.startsWith('/api/v1/jobs/events?')
  const target = http.request(upstream + request.url, {
    method: request.method, headers: { ...request.headers, host: '127.0.0.1:18079' },
  }, (incoming) => {
    response.writeHead(incoming.statusCode, incoming.headers)
    if (events) {
      response.flushHeaders()
      const connection = { id: connections.length + 1, job: new URL(request.url, base).searchParams.get('job_id'), events: [] }
      streams.set(response, connection)
      connections.push(connection)
      console.log('SSE open', connection.id, request.url, incoming.statusCode)
      const decoder = new StringDecoder('utf8')
      let pending = ''
      incoming.on('data', (data) => {
        pending += decoder.write(data)
        let end
        while ((end = pending.indexOf('\n\n')) >= 0) {
          const frame = pending.slice(0, end)
          pending = pending.slice(end + 2)
          const match = /^event: (\w+)\ndata: (.+)$/m.exec(frame)
          if (!match) continue
          const { text, ...payload } = JSON.parse(match[2])
          connection.events.push({ name: match[1], text, ...payload })
          console.log('SSE event', connection.id, match[1], JSON.stringify(payload))
        }
      })
    }
    incoming.pipe(response)
  })
  response.on('close', () => {
    const connection = streams.get(response)
    if (connection) console.log('SSE close', connection.id, connection.job)
    streams.delete(response)
    target.destroy()
  })
  target.on('error', () => { if (!response.destroyed) response.destroy() })
  request.pipe(target)
})
async function ready() {
  for (let i=0;i<100;i++) {
    try { if ((await fetch(upstream + '/health')).ok) return } catch {}
    await new Promise(resolve=>setTimeout(resolve,100))
  }
  throw Error('Backend failed to start')
}
async function stop() {
  if (!backend || backend.exitCode !== null || backend.signalCode !== null) return
  const exit = once(backend, 'exit')
  backend.kill('SIGTERM')
  await exit
}
async function start(timeout = '900', importer = join(native, 'GraphicsEngineBenchmarkImport')) {
  await stop()
  const previous = backend?.pid
  backend = spawn(python, ['-m', 'performance_hub'], {
    cwd: root,
    stdio: ['ignore', log, log],
    env: {
      ...process.env,
      PERFORMANCE_HUB_PORT: '18079',
      PERFORMANCE_HUB_REPOSITORY_ROOT: root,
      PERFORMANCE_HUB_DATA_ROOT: dataRoot,
      PERFORMANCE_HUB_STORAGE_PROBE: join(native, 'performance-hub-storage-probe'),
      PERFORMANCE_HUB_NATIVE_IMPORT: importer,
      HUB_E2E_REAL_IMPORT: join(native, 'GraphicsEngineBenchmarkImport'),
      HUB_E2E_RELEASE_IMPORT: releaseImport,
      PERFORMANCE_HUB_ALLOWED_ORIGINS: JSON.stringify([base]),
      PERFORMANCE_HUB_JOB_TIMEOUT_SECONDS: timeout,
    },
  })
  await ready()
  console.log(previous ? 'RESTART backend' : 'START backend', JSON.stringify({ previous, pid: backend.pid, dataRoot, timeout }))
}
const statusLabels = {
  queued: 'В очереди', preparing: 'Подготовка', building: 'Сборка', running: 'Выполняется',
  importing: 'Импорт результатов', completed: 'Завершено', failed: 'Ошибка', cancelled: 'Отменено',
  interrupted: 'Прервано', unsupported: 'Не поддерживается',
}
async function status(page, expected) {
  await page.getByText(`Статус задачи: ${statusLabels[expected]}`, { exact: true }).waitFor({ timeout: 45000 })
}
async function waitUntil(check, description) {
  const end = Date.now() + 10000
  while (!(await check())) {
    assert(Date.now() < end, description)
    await new Promise((resolve) => setTimeout(resolve, 50))
  }
}
function observePage(page, browser) {
  page.on('console', (message) => console.log('CONSOLE', browser, message.type(), message.text()))
  page.on('pageerror', (error) => {
    pageErrors.push(error.message)
    console.error('PAGE ERROR', browser, error.message)
  })
}
async function audit(page, screen) {
  if (!axe) return
  await page.addScriptTag({ path: axe })
  const results = await page.evaluate(async () => {
    const { violations, incomplete } = await window.axe.run({
      runOnly: { type: 'tag', values: ['wcag2a', 'wcag2aa', 'wcag21a', 'wcag21aa'] },
    })
    return {
      violations: violations.map(({ id, impact, nodes }) => ({ id, impact, targets: nodes.map((node) => node.target) })),
      manual: incomplete.map(({ id }) => id),
    }
  })
  console.log('ACCESSIBILITY', screen, JSON.stringify(results))
  assert(!results.violations.some(({ impact }) => impact === 'critical' || impact === 'serious'))
}
async function selectCasesWithKeyboard(page, tabKey = 'Tab') {
  const search = page.getByRole('searchbox')
  for (const name of cases) {
    await search.fill(name)
    const checkbox = page.getByRole('checkbox', { name, exact: true })
    await checkbox.waitFor()
    await search.focus()
    for (let tab = 0; tab < 9; tab++) {
      await page.keyboard.press(tabKey)
      if (await checkbox.evaluate((element) => document.activeElement === element)) break
    }
    assert(await checkbox.evaluate((element) => {
      const style = getComputedStyle(element)
      return document.activeElement === element && element.matches(':focus-visible') &&
        style.outlineStyle === 'solid' && parseFloat(style.outlineWidth) >= 2
    }))
    await page.keyboard.press('Space')
    assert(await checkbox.isChecked())
    console.log('KEYBOARD', tabKey, '/ focus-visible / Space', name)
  }
  await search.fill('')
  await page.getByText(/Выбрано кейсов: 2 из \d+/).waitFor()
}
async function choose(page, preset) {
  await page.goto(base + '/run-presets')
  await page.getByLabel('Сохранённый пресет').selectOption(preset)
  await page.getByRole('heading', {name:'Редактирование пресета',exact:true}).waitFor()
}
async function launch(page, preset) {
  await choose(page,preset)
  await page.getByRole('button',{name:'Проверить параметры запуска'}).click()
  const confirm=page.getByRole('region',{name:'Подтверждение запуска'})
  await confirm.waitFor()
  assert.deepEqual((await confirm.locator('li').allTextContents()).sort(),[...cases].sort())
  const response=page.waitForResponse(r=>r.url().endsWith('/api/v1/jobs') && r.request().method()==='POST')
  await confirm.getByRole('button',{name:'Запустить бенчмарк'}).press('Enter')
  const accepted=await response
  assert.equal(accepted.status(),202)
  const job=await accepted.json()
  assert.deepEqual(accepted.request().postDataJSON(), { preset_id: preset, revision: job.revision })
  console.log('HTTP launch input', JSON.stringify(accepted.request().postDataJSON()))
  console.log('POST', '/api/v1/jobs', accepted.status(), JSON.stringify(job))
  await page.waitForURL(/\/benchmarks\?job=/)
  return job.id
}
async function mainCommit(page) {
  return page.getByRole('region',{name:'Детали запуска'}).locator('dt').filter({hasText:/^Коммит$/}).locator('xpath=following-sibling::dd[1]').textContent()
}
async function detail(page, id) {
  await page.getByRole('heading',{name:'Запуск ' + id,exact:true}).waitFor()
  const main=page.getByRole('region',{name:'Детали запуска'})
  assert.equal(await main.locator('h5').count(),2)
  assert.deepEqual((await main.locator('h5').allTextContents()).sort(),[...cases].sort())
  assert.equal(await main.getByText('Измерено · время ЦП',{exact:true}).count(),2)
  assert.equal(await main.getByRole('list',{name:'Записанные метрики'}).count(),2)
  console.log('DOM', id, JSON.stringify(await main.locator('h5').allTextContents()), '2 measured outcomes and metric lists')
}
;(async()=>{
  assert(native, 'Set HUB_E2E_NATIVE to the directory containing the native probe and importer')
  assert.equal(git('status', '--porcelain'), '', 'Use a clean checkout')
  assert(!fs.existsSync(buildDir), 'Use a clean checkout with no cmake-build-benchmark directory')
  assert(!fs.existsSync(offlineReport), 'Use a checkout without a previous offline report')
  assert.deepEqual(fs.readdirSync(dataRoot), [])
  assert(fs.existsSync(join(__dirname, '../dist/index.html')), 'Run npm run build first')
  console.log('CHECKOUT', head, 'dirty=false', 'benchmark build absent', 'data directory empty')
  log = fs.openSync(join(dataRoot, 'backend.log'), 'w')
  await new Promise(ok=>proxy.listen(18080,'127.0.0.1',ok))
  await start()
  const browser=await chromium.launch({executablePath:process.env.HUB_E2E_CHROMIUM || undefined})
  try {
    const context=await browser.newContext()
    const page=await context.newPage()
    observePage(page, 'Chromium')
    assert.deepEqual(await context.cookies(), [])
    let builds=0
    page.on('request',r=>{if(r.url().endsWith('/api/v1/builds') && r.method()==='POST') builds++})
    await page.goto(base+'/run-presets')
    assert.deepEqual(await page.evaluate(()=>[localStorage.length,sessionStorage.length]), [0,0])
    const starterPresets = page.getByLabel('Сохранённый пресет')
    await starterPresets.getByRole('option', {name: /^Quick Smoke/}).waitFor({state:'attached'})
    assert.equal(await starterPresets.getByRole('option').count(),17)
    console.log('BROWSER Chromium',browser.version(),'fresh context; no cookies/local/session storage; 16 starter presets')
    await page.goto(base+'/runs')
    await page.getByRole('heading',{name:'Нет сохранённых запусков'}).waitFor()
    console.log('DOM fresh data: no saved Runs')
    const before = page.waitForResponse(r=>r.url().includes('/api/v1/catalog?') && r.ok())
    await page.goto(base+'/benchmarks')
    await page.getByRole('heading',{name:'Бенчмарки ещё не собраны'}).waitFor()
    assert.equal((await (await before).json()).status,'not_built')
    assert(await page.getByRole('button', { name: 'Создать пресет из выбранных кейсов' }).isDisabled())
    assert.equal(await page.getByRole('button', { name: 'Запустить бенчмарк' }).count(), 0)
    console.log('GET /api/v1/catalog 200 not_built; launch unavailable')
    const buildResponse=page.waitForResponse(r=>r.url().endsWith('/api/v1/builds') && r.status()===202)
    await page.getByRole('button',{name:'Собрать бенчмарки'}).press('Enter')
    const buildJob=await (await buildResponse).json()
    console.log('POST /api/v1/builds 202',JSON.stringify(buildJob))
    assert.equal(buildJob.kind,'build')
    await page.getByText(/^Статус задачи: (Завершено|Ошибка|Отменено|Прервано|Не поддерживается)$/).waitFor({ timeout: 900000 })
    const buildStatus = await page.getByText(/^Статус задачи: /).textContent()
    assert.equal(buildStatus, 'Статус задачи: Завершено', JSON.stringify(await page.getByRole('alert').allTextContents()))
    const completedBuild = await (await page.request.get(base + '/api/v1/jobs/' + buildJob.id)).json()
    assert.equal(completedBuild.run_id, null)
    console.log('HTTP completed Build', JSON.stringify(completedBuild))
    await page.getByText('Передача журнала завершена.',{exact:true}).waitFor()
    await page.getByText(/Выбрано кейсов: 0 из \d+/).waitFor({timeout:15000})
    assert.equal(await page.getByRole('link',{name:'Детали запуска'}).count(),0)
    const binary=join(buildDir,'GraphicsEngineBenchmarks')
    const binaryHash=sha256(binary)
    console.log('BUILT',JSON.stringify({head, sha256:binaryHash, build_job:buildJob.id}))
    const proceed = page.getByRole('button', { name: 'Создать пресет из выбранных кейсов' })
    assert(await proceed.isDisabled())
    const search = page.getByRole('searchbox')
    await search.fill('BM_Logging')
    await page.getByRole('button', { name: 'Выбрать все показанные' }).press('Enter')
    assert(await page.getByRole('checkbox', { name: cases[1], exact: true }).isChecked())
    await page.getByRole('button', { name: 'Снять выделение' }).press('Enter')
    assert(await proceed.isDisabled())
    await selectCasesWithKeyboard(page)
    const partial = await page.getByRole('checkbox').evaluateAll((elements) => elements
      .filter((element) => element.indeterminate).map((element) => element.getAttribute('aria-label')))
    assert(partial.length > 0)
    console.log('DOM ready catalog; Выбрать все показанные, Снять выделение, mixed groups', JSON.stringify(partial))
    await audit(page, 'Chromium catalog')
    await page.getByRole('button',{name:'Создать пресет из выбранных кейсов'}).press('Enter')
    await page.getByRole('heading',{name:'Новый пресет',exact:true}).waitFor()
    assert(await page.getByRole('heading', { name: 'Пресеты', exact: true })
      .evaluate((element) => document.activeElement === element))
    console.log('KEYBOARD route change focuses the Run Presets heading')
    await page.getByLabel('Имя пресета').fill('R1 browser two cases')
    await page.getByLabel('Минимальное время замера, с').fill('0.035')
    const response=page.waitForResponse(r=>r.url().endsWith('/api/v1/presets') && r.request().method()==='POST')
    await page.getByRole('button',{name:'Создать пресет',exact:true}).click()
    const created=await response
    assert.equal(created.status(),201)
    const preset=await created.json()
    assert.equal(preset.revision, 1)
    assert.equal(preset.build_if_needed,false)
    const submitted = created.request().postDataJSON()
    assert.deepEqual(Object.keys(submitted).sort(), [
      'build_if_needed', 'build_profile', 'cases', 'description', 'measurement', 'name', 'tags', 'workload',
    ])
    assert.deepEqual(submitted.measurement, { warmup_seconds: 0, repetitions: 1, min_time_seconds: 0.035, flags: [] })
    assert.deepEqual([...submitted.cases].sort(), [...cases].sort())
    console.log('HTTP preset input', JSON.stringify(submitted))
    const invalid = await page.request.post(base + '/api/v1/presets/validate', {
      headers: { Origin: base }, data: { ...submitted, cases: ['BM_R1AcceptanceUnregistered'] },
    })
    assert(!invalid.ok())
    console.log('HTTP invalid selection', invalid.status(), JSON.stringify(await invalid.json()))
    assert.deepEqual([...preset.cases].sort(),[...cases].sort())
    console.log('POST /api/v1/presets',created.status(),JSON.stringify(preset))
    const runs=[]
    const snapshots=[]
    const jobIds=[]
    let revision = 1
    await audit(page, 'Chromium preset')
    for(let i=0;i<2;i++){
      if (i === 1) revision = await saveRevision(page, preset.preset_id, revision, '0.045')
      const job=await launch(page,preset.preset_id)
      jobIds.push(job)
      await status(page,'completed')
      await page.getByText('Передача журнала завершена.',{exact:true}).waitFor()
      const link=page.getByRole('link',{name:'Детали запуска'})
      const id=new URL(await link.getAttribute('href'),base).searchParams.get('run')
      const savedRunResponse=page.waitForResponse(r=>r.url().includes('/api/v1/runs/'+id+'?'))
      await link.press('Enter')
      await detail(page,id)
      const res=await savedRunResponse
      const result=await res.json()
      assert.equal(result.summary.job_id,job)
      assert.equal(result.summary.case_count,2)
      assert.equal(result.summary.revision, revision)
      assert.equal(result.config.revision, revision)
      assert.deepEqual([...result.config.cases].sort(), [...cases].sort())
      assert.equal(result.config.measurement.min_time_seconds, i === 0 ? 0.035 : 0.045)
      snapshots.push(result)
      assert.equal(result.config.binary_fingerprint, 'sha256:'+binaryHash)
      assert.equal(result.summary.git_commit,null)
      const report = JSON.parse(fs.readFileSync(join(dataRoot, 'jobs', job, 'report.json'), 'utf8'))
      const raw = report.context
      const measured = [...new Set(report.benchmarks.map((row) => row.run_name))].sort()
      assert.deepEqual(measured, [...cases].sort())
      console.log('NATIVE measurement', JSON.stringify({ job, id, revision, measured, rows: report.benchmarks.length }))
      await audit(page, 'Chromium Детали запуска revision ' + revision)
      assert.equal(raw.performance_hub_job_id,job)
      assert(!('git_commit' in raw) && !('git' in raw))
      const context=await mainCommit(page)
      assert.equal(context,'Недоступно')
      console.log('GET',new URL(res.url()).pathname,res.status(),JSON.stringify(result))
      console.log('RUNNER REPORT',JSON.stringify({job_id:job,run_id:id,binary_fingerprint:result.config.binary_fingerprint,
        git_commit_present:'git_commit' in raw,git_alias_present:'git' in raw,ui_commit:context}))
      runs.push(id)
    }
    assert.notEqual(runs[0],runs[1])
    assert.notEqual(jobIds[0], jobIds[1])
    for (const prefix of ['configure', 'build']) {
      for (const id of jobIds) assert(!fs.readdirSync(join(dataRoot, 'jobs', id)).some((file) => file.startsWith(prefix + '.')))
    }
    assert.equal(builds,1)
    console.log('HTTP observed exactly one explicit Build across two launches')
    await page.reload()
    await detail(page, runs[1])
    await verifyPersistence(page, runs, snapshots)
    await start()
    await verifyPersistence(page, runs, snapshots)
    console.log('PERSISTENCE summaries, immutable configs and all metrics match before and after restart')
    revision = await saveRevision(page, preset.preset_id, revision, '15')
    const active=await launch(page,preset.preset_id)
    await status(page,'running')
    await page.getByText('Показаны последние доступные строки журнала.',{exact:true}).waitFor()
    assert(streams.size)
    const initial = connections.find(({ job }) => job === active)
    assert(initial)
    await waitUntil(() => initial.events.some(({ name }) => name === 'log'), 'Measurement emits a real SSE log')
    for (const [stream, connection] of streams) if (connection.job === active) stream.destroy()
    await page.getByText(/^Восстанавливаем подключение к журналу/).waitFor()
    await page.getByText('Показаны последние доступные строки журнала.',{exact:true}).waitFor({timeout:15000})
    const reconnect = connections.find(({ id, job }) => id > initial.id && job === active)
    assert(reconnect?.events.some(({ name }) => name === 'log_reset'))
    await status(page, 'running')
    const cancel=page.waitForResponse(r=>r.url().endsWith('/jobs/'+active+'/cancel'))
    await page.getByRole('button',{name:'Отменить задачу'}).press('Enter')
    console.log('POST cancel', (await cancel).status(), active)
    await status(page,'cancelled')
    await page.getByText('Передача журнала завершена.',{exact:true}).waitFor()
    assert(reconnect.events.some(({ name }) => name === 'log_end'))
    await verifyLogTail(page, reconnect)
    await waitUntil(() => ![...streams.values()].some(({ job }) => job === active), 'Terminal stream closed')
    assertSameCheckout()
    console.log('PASS Chromium: keyboard, reload, restart, SSE reset, cancel, no hidden builds')
    await page.goto(base+'/benchmarks?job='+active)
    await status(page,'cancelled')
    const retry=page.waitForResponse(r=>r.url().endsWith('/api/v1/jobs') && r.request().method()==='POST')
    page.once('dialog',dialog=>dialog.accept())
    await page.getByRole('button',{name:'Запустить заново'}).click()
    const retried=await retry
    assert.equal(retried.status(),202)
    const newJob=await retried.json()
    assert.notEqual(newJob.id,active)
    assert.equal(newJob.preset_id,preset.preset_id)
    assert.equal(newJob.revision,revision)
    console.log('POST retry 202',JSON.stringify(newJob))
    await page.waitForURL(u=>u.searchParams.get('job')===newJob.id)
    await status(page, 'running')
    await waitUntil(() => [...streams.values()].some(({ job }) => job === newJob.id), 'Retry stream connected')
    const retryStream = [...streams.values()].find(({ job }) => job === newJob.id)
    await page.getByRole('link', { name: active, exact: true }).press('Enter')
    await status(page, 'cancelled')
    await waitUntil(() => ![...streams.values()].includes(retryStream), 'Switching Jobs closes the old stream')
    await page.getByRole('link', { name: newJob.id, exact: true }).press('Enter')
    await status(page, 'running')
    await waitUntil(() => [...streams.values()].some(({ job }) => job === newJob.id), 'Selected stream reconnected')
    await page.getByRole('link', { name: 'История запусков', exact: true }).press('Enter')
    await waitUntil(() => ![...streams.values()].some(({ job }) => job === newJob.id), 'Leaving Benchmarks closes the stream')
    await page.goto(base + '/benchmarks?job=' + newJob.id)
    await page.getByRole('button',{name:'Отменить задачу'}).press('Enter')
    console.log('SSE cleanup verified on job switch and page navigation')
    await status(page,'cancelled')
    await page.getByText('Передача журнала завершена.',{exact:true}).waitFor()
    const second = await webkit.launch()
    try {
      const secondContext = await second.newContext()
      assert.deepEqual(await secondContext.cookies(), [])
      console.log('BROWSER WebKit',second.version(),'fresh context; no cookies')
      const smoke = await secondContext.newPage()
      observePage(smoke, 'WebKit')
      await smoke.goto(base + '/benchmarks')
      // macOS WebKit uses Option+Tab to reach every control with its default preferences.
      await selectCasesWithKeyboard(smoke, process.platform === 'darwin' ? 'Alt+Tab' : 'Tab')
      assert(await smoke.getByRole('button', { name: 'Собрать бенчмарки' }).isEnabled())
      await audit(smoke, 'WebKit catalog')
      await smoke.getByRole('button', { name: 'Создать пресет из выбранных кейсов' }).press('Enter')
      await smoke.getByRole('heading', { name: 'Новый пресет', exact: true }).waitFor()
      assert(await smoke.getByRole('heading', { name: 'Пресеты', exact: true })
        .evaluate((element) => document.activeElement === element))
      await smoke.getByLabel('Имя пресета').fill('WebKit smoke without save')
      await audit(smoke, 'WebKit preset')
      await choose(smoke, preset.preset_id)
      await waitUntil(() => smoke.getByRole('button', { name: 'Проверить параметры запуска' }).isEnabled(), 'WebKit launch control')
      await smoke.goto(base+'/runs')
      await smoke.getByRole('link',{name:runs[1],exact:true}).press('Enter')
      await detail(smoke,runs[1])
      await audit(smoke, 'WebKit Детали запуска')
      await smoke.goto(base+'/benchmarks?job='+active)
      await status(smoke,'cancelled')
      await smoke.getByText('Передача журнала завершена.',{exact:true}).waitFor()
      await audit(smoke, 'WebKit job')
      console.log('PASS WebKit: keyboard catalog/preset, saved Run and terminal job/log drain')
    } finally { await second.close() }
    await start('0.005')
    const failed=await launch(page,preset.preset_id)
    await status(page,'failed')
    await page.getByText('Передача журнала завершена.',{exact:true}).waitFor()
    console.log('DOM runner failure', failed, JSON.stringify(await page.getByRole('alert').allTextContents()))

    const failure = await page.getByRole('alert').allTextContents()
    assert.equal(await page.getByRole('link', { name: 'Детали запуска' }).count(), 0)
    const failedJob = await (await page.request.get(base + '/api/v1/jobs/' + failed)).json()
    assert.equal(failedJob.run_id, null)
    console.log('HTTP failed job', JSON.stringify(failedJob))
    assert(failure.some((message)=>message.includes('Benchmark configuration failed')))
    await start()
    assertSameCheckout()
    const capture = execFileSync('bash',['benchmarks/run.sh',
      '--benchmark_filter=^(BM_Smoke|BM_LoggingRuntimeDisabledCategory)$','--benchmark_min_time=0.035s'],{
        cwd:root,encoding:'utf8',stdio:['ignore','pipe','pipe'],
      })
    assert(capture)
    assert.equal(sha256(binary),binaryHash, 'Offline runner must use the same binary')
    const offline = reportContext(offlineReport)
    assert.equal(offline.git_commit,head)
    assert.equal(String(offline.git_dirty),'false')
    const names=JSON.parse(fs.readFileSync(offlineReport,'utf8')).benchmarks.map(row=>row.run_name)
    assert.deepEqual([...new Set(names)].sort(),[...cases].sort())
    const offlineRun=execFileSync(python,['-m','performance_hub.application.import_service',offlineReport,
      '--storage-root',dataRoot,'--native-import',join(native,'GraphicsEngineBenchmarkImport')],{cwd:root,encoding:'utf8'}).trim()
    const listed=page.waitForResponse(r=>r.url().includes('/api/v1/runs?') && r.ok())
    await page.goto(base+'/runs')
    const listing=(await (await listed).json()).items.find(run=>run.run_id===offlineRun)
    assert.equal(listing.git_commit,head)
    const link=page.getByRole('link',{name:offlineRun,exact:true})
    const row=page.locator('tr').filter({has:link})
    await row.getByText(head.slice(0,12),{exact:true}).waitFor()
    const provenanceResponse=page.waitForResponse(r=>r.url().includes('/api/v1/runs/'+offlineRun+'?') && r.ok())
    await link.press('Enter')
    await detail(page,offlineRun)
    const published=(await (await provenanceResponse).json()).summary
    assert.equal(published.git_commit,head)
    assert.equal(published.job_id,null)
    assert.equal(await mainCommit(page),head)
    console.log('OFFLINE PROVENANCE',JSON.stringify({checkout:head,report_sha256:sha256(offlineReport),
      binary_sha256:binaryHash,report_git_commit:offline.git_commit,api_git_commit:published.git_commit,
      ui_git_commit:await mainCommit(page),run_id:offlineRun,case_count:published.case_count}))
    console.log('FAULT SCENARIOS: fixtures and import gate start after native acceptance')
    await verifyCatalogErrors(page, preset.preset_id)
    await verifyImportCancellation(page, preset.preset_id, revision)
    assert.deepEqual(pageErrors, [])
    console.log('PASS FEATURE-0669 browser verification')
  } finally { await browser.close() }
})().catch(error=>{console.error(error);process.exitCode=1}).finally(async()=>{
  proxy.closeAllConnections()
  proxy.close()
  fs.closeSync(fs.openSync(releaseImport, 'a'))
  await stop()
  if (log !== undefined) fs.closeSync(log)
})
function assertSameCheckout() {
  assert.equal(git('rev-parse','HEAD'),head)
  assert.equal(git('status','--porcelain'),'')
}

async function saveRevision(page, id, current, seconds) {
  await choose(page, id)
  await page.getByLabel('Минимальное время замера, с').fill(seconds)
  const updated = page.waitForResponse((response) =>
    response.url().endsWith('/api/v1/presets/' + id) && response.request().method() === 'PUT')
  const save = page.getByRole('button', { name: 'Сохранить версию' })
  await waitUntil(() => save.isEnabled(), 'Wait for the current catalog to validate the edited preset')
  await save.press('Enter')
  const response = await updated
  assert(response.ok())
  assert.equal(response.request().headers()['if-match'], `"${current}"`)
  const preset = await response.json()
  assert.equal(preset.revision, current + 1)
  await page.getByText('Сохранённая конфигурация запуска · версия ' + preset.revision, { exact: true }).waitFor()
  console.log('HTTP revision', response.status(), JSON.stringify({ id, previous: current, revision: preset.revision, measurement: preset.measurement }))
  return preset.revision
}

async function verifyPersistence(page, runs, snapshots) {
  await page.goto(base + '/runs')
  for (const id of runs) await page.getByRole('link', { name: id, exact: true }).waitFor()
  for (const [index, id] of runs.entries()) {
    const response = page.waitForResponse((item) => item.url().includes('/api/v1/runs/' + id + '?'))
    if (index === 0) {
      await page.getByRole('link', { name: id, exact: true }).press('Enter')
    } else {
      await page.goto(base + '/runs?run=' + id)
    }
    await detail(page, id)
    assert.deepEqual(await (await response).json(), snapshots[index])
    assert.equal(await mainCommit(page), 'Недоступно')
  }
}

async function verifyLogTail(page, connection) {
  const tails = new Map()
  for (const { name, reason, source, stream, offset, next_offset, text } of connection.events) {
    if (name === 'log_reset' && reason === 'reconnect') tails.clear()
    else if (name === 'log_reset') tails.set(source + '/' + stream, { offset, text: '' })
    else if (name === 'log') {
      const key = source + '/' + stream
      const previous = tails.get(key) ?? { offset: 0, text: '' }
      assert.equal(offset, previous.offset, 'No repeated or missing SSE offsets within a stream')
      tails.set(key, { offset: next_offset, text: (previous.text + text).slice(-65536) })
    }
  }
  assert(tails.size)
  for (const [stream, { text }] of tails) {
    if (text) assert.equal(await page.locator('pre[aria-label="' + stream + '"]').textContent(), text)
  }
  console.log('SSE browser log tails match current connection without duplicates')
}

async function verifyCatalogErrors(page, preset) {
  const pattern = '**/api/v1/catalog?*'
  const response = await page.request.get(base + '/api/v1/catalog?build_profile=benchmark')
  assert(response.ok())
  const catalog = await response.json()
  assert.equal(catalog.status, 'ready')
  const stale = (route) => route.fulfill({ json: { ...catalog, status: 'stale', cases: [], diagnostic: 'Stale catalog fixture' } })
  await page.route(pattern, stale)
  await page.goto(base + '/benchmarks')
  await page.getByRole('heading', { name: 'Сборка бенчмарков устарела' }).waitFor()
  assert(await page.getByRole('button', { name: 'Создать пресет из выбранных кейсов' }).isDisabled())
  await page.unroute(pattern, stale)

  const unavailable = (route) => route.fulfill({
    status: 503,
    json: { error: { code: 'catalog_unavailable', message: 'Catalog unavailable fixture' } },
  })
  await page.route(pattern, unavailable)
  await page.goto(base + '/benchmarks')
  await page.getByRole('heading', { name: 'Каталог бенчмарков недоступен' }).waitFor()
  assert(await page.getByRole('button', { name: 'Создать пресет из выбранных кейсов' }).isDisabled())
  await page.unroute(pattern, unavailable)

  const removed = (route) => route.fulfill({ json: {
    ...catalog, cases: catalog.cases.filter(({ name }) => name !== cases[1]),
  } })
  await page.route(pattern, removed)
  await choose(page, preset)
  await page.getByText('Некоторые выбранные кейсы больше не зарегистрированы в этом профиле.').waitFor()
  assert(await page.getByRole('button', { name: 'Проверить параметры запуска' }).isDisabled())
  assert(await page.getByRole('button', { name: 'Сохранить версию' }).isDisabled())
  await page.unroute(pattern, removed)
  console.log('PASS fixtures: stale, unavailable and stale preset selection block launch')
}

async function verifyImportCancellation(page, preset, revision) {
  fs.writeFileSync(gatedImporter, [
    '#!/bin/sh',
    'while [ ! -f "$HUB_E2E_RELEASE_IMPORT" ]; do sleep 0.1; done',
    'exec "$HUB_E2E_REAL_IMPORT" "$@"',
    '',
  ].join('\n'), { mode: 0o700 })
  await start('900', gatedImporter)
  await saveRevision(page, preset, revision, '0.035')
  const job = await launch(page, preset)
  try {
    await status(page, 'importing')
    assert.equal(await page.getByRole('button', { name: 'Отменить задачу' }).count(), 0)
    await page.getByText('Задача сохраняет результат. При импорте отмена недоступна.').waitFor()
    const response = await page.request.post(base + '/api/v1/jobs/' + job + '/cancel', { headers: { Origin: base } })
    assert.equal(response.status(), 409)
    const error = await response.json()
    assert.equal(error.error.code, 'job_importing')
    console.log('HTTP gated native import rejects cancel', job, response.status(), JSON.stringify(error))
  } finally {
    fs.closeSync(fs.openSync(releaseImport, 'a'))
  }
  await status(page, 'completed')
  await page.getByRole('link', { name: 'Детали запуска' }).waitFor()
}
