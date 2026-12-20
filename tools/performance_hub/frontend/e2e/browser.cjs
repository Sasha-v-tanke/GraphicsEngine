const assert = require('node:assert/strict')
const http = require('node:http')
const fs = require('node:fs')
const { spawn, execFileSync } = require('node:child_process')
const { createHash } = require('node:crypto')
const { resolve, join } = require('node:path')
const { tmpdir } = require('node:os')
const { once } = require('node:events')
const { chromium, webkit } = require(process.env.HUB_E2E_PLAYWRIGHT ?? 'playwright-core')

const root = resolve(__dirname, '../../../..')
const python = process.env.HUB_E2E_PYTHON ?? 'python3'
const native = process.env.HUB_E2E_NATIVE
const upstream = 'http://127.0.0.1:18079'
const base = 'http://127.0.0.1:18080'
const streams = new Set()
const cases = ['BM_Smoke', 'BM_LoggingRuntimeDisabledCategory']
const buildDir = join(root, 'cmake-build-benchmark')
const offlineReport = join(root, 'benchmarks/result/latest.json')
const dataRoot = fs.mkdtempSync(join(tmpdir(), 'performance-hub-browser-'))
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
      streams.add(response)
      console.log('SSE', request.url, incoming.statusCode)
      incoming.on('data', (data) => {
        for (const event of data.toString().matchAll(/event: (log_reset|log_end)\ndata: (.+)/g))
          console.log('SSE', event[1], event[2])
      })
    }
    incoming.pipe(response)
  })
  response.on('close', () => { streams.delete(response); target.destroy() })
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
async function start(timeout = '900') {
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
      PERFORMANCE_HUB_NATIVE_IMPORT: join(native, 'GraphicsEngineBenchmarkImport'),
      PERFORMANCE_HUB_ALLOWED_ORIGINS: JSON.stringify([base]),
      PERFORMANCE_HUB_JOB_TIMEOUT_SECONDS: timeout,
    },
  })
  await ready()
  console.log(previous ? 'RESTART backend' : 'START backend', JSON.stringify({ previous, pid: backend.pid, dataRoot, timeout }))
}
const statusLabels = {
  completed: 'Завершено', failed: 'Ошибка', cancelled: 'Отменено', running: 'Выполняется',
}
async function status(page, expected) {
  await page.getByText(`Статус задачи: ${statusLabels[expected]}`, {exact:true}).waitFor({timeout:45000})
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
  await confirm.getByRole('button',{name:'Запустить бенчмарк'}).click()
  const accepted=await response
  assert.equal(accepted.status(),202)
  const job=await accepted.json()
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
    console.log('GET /api/v1/catalog 200 not_built')
    const buildResponse=page.waitForResponse(r=>r.url().endsWith('/api/v1/builds') && r.status()===202)
    await page.getByRole('button',{name:'Собрать бенчмарки'}).press('Enter')
    const buildJob=await (await buildResponse).json()
    console.log('POST /api/v1/builds 202',JSON.stringify(buildJob))
    assert.equal(buildJob.kind,'build')
    await page.getByText('Статус задачи: Завершено',{exact:true}).waitFor({timeout:900000})
    await page.getByText('Передача журнала завершена.',{exact:true}).waitFor()
    await page.getByText(/Выбрано кейсов: 0 из \d+/).waitFor({timeout:15000})
    assert.equal(await page.getByRole('link',{name:'Детали запуска'}).count(),0)
    const binary=join(buildDir,'GraphicsEngineBenchmarks')
    const binaryHash=sha256(binary)
    console.log('BUILT',JSON.stringify({head, sha256:binaryHash, build_job:buildJob.id}))
    const search=page.getByRole('searchbox')
    for (const name of cases) {
      await search.fill(name)
      const checkbox=page.getByRole('checkbox',{name,exact:true})
      await checkbox.waitFor()
      await search.focus()
      for(let tab=0;tab<9;tab++){
        await page.keyboard.press('Tab')
        if(await checkbox.evaluate(el=>document.activeElement===el)) break
      }
      assert.equal(await checkbox.evaluate(el=>document.activeElement===el && el.matches(':focus-visible')),true)
      await page.keyboard.press('Space')
      assert.equal(await checkbox.isChecked(),true)
      console.log('KEYBOARD Tab / focus-visible / Space', name)
    }
    await page.getByText(/Выбрано кейсов: 2 из \d+/).waitFor()
    await page.getByRole('button',{name:'Создать пресет из выбранных кейсов'}).press('Enter')
    await page.getByRole('heading',{name:'Новый пресет',exact:true}).waitFor()
    await page.getByLabel('Имя пресета').fill('R1 browser two cases')
    await page.getByLabel('Минимальное время замера, с').fill('0.035')
    const response=page.waitForResponse(r=>r.url().endsWith('/api/v1/presets') && r.request().method()==='POST')
    await page.getByRole('button',{name:'Создать пресет',exact:true}).click()
    const created=await response
    assert.equal(created.status(),201)
    const preset=await created.json()
    assert.equal(preset.build_if_needed,false)
    assert.deepEqual([...preset.cases].sort(),[...cases].sort())
    console.log('POST /api/v1/presets',created.status(),JSON.stringify(preset))
    const runs=[]
    for(let i=0;i<2;i++){
      const job=await launch(page,preset.preset_id)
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
      assert.equal(result.config.binary_fingerprint, 'sha256:'+binaryHash)
      assert.equal(result.summary.git_commit,null)
      const raw=reportContext(join(dataRoot,'jobs',job,'report.json'))
      assert.equal(raw.performance_hub_job_id,job)
      assert(!('git_commit' in raw) && !('git' in raw))
      const context=await mainCommit(page)
      assert.equal(context,'Недоступно')
      console.log('GET',new URL(res.url()).pathname,res.status(),JSON.stringify(result.summary))
      console.log('RUNNER REPORT',JSON.stringify({job_id:job,run_id:id,binary_fingerprint:result.config.binary_fingerprint,
        git_commit_present:'git_commit' in raw,git_alias_present:'git' in raw,ui_commit:context}))
      runs.push(id)
    }
    assert.notEqual(runs[0],runs[1])
    assert.equal(builds,1)
    console.log('HTTP observed exactly one explicit Build across two launches')
    await page.reload()
    await detail(page,runs[1])
    await start()
    await page.reload()
    await detail(page,runs[1])
    await page.getByRole('link',{name:'Все сохранённые запуски'}).press('Enter')
    for(const id of runs) await page.getByRole('link',{name:id,exact:true}).waitFor()
    await page.getByRole('link',{name:runs[0],exact:true}).press('Enter')
    await detail(page,runs[0])
    console.log('DOM after backend restart: both Run IDs in listing and details readable')
    await choose(page,preset.preset_id)
    await page.getByLabel('Минимальное время замера, с').fill('15')
    await page.getByRole('button',{name:'Сохранить версию'}).click()
    await page.getByText('Сохранённая конфигурация запуска · версия 2',{exact:true}).waitFor()
    const active=await launch(page,preset.preset_id)
    await status(page,'running')
    await page.getByText('Показаны последние доступные строки журнала.',{exact:true}).waitFor()
    assert(streams.size)
    for(const stream of streams) stream.destroy()
    await page.getByText(/^Восстанавливаем подключение к журналу/).waitFor()
    await page.getByText('Показаны последние доступные строки журнала.',{exact:true}).waitFor({timeout:15000})
    const cancel=page.waitForResponse(r=>r.url().endsWith('/jobs/'+active+'/cancel'))
    await page.getByRole('button',{name:'Отменить задачу'}).press('Enter')
    console.log('POST cancel', (await cancel).status(), active)
    await status(page,'cancelled')
    await page.getByText('Передача журнала завершена.',{exact:true}).waitFor()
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
    assert.equal(newJob.revision,2)
    console.log('POST retry 202',JSON.stringify(newJob))
    await page.waitForURL(u=>u.searchParams.get('job')===newJob.id)
    await page.getByRole('button',{name:'Отменить задачу'}).click()
    await status(page,'cancelled')
    await page.getByText('Передача журнала завершена.',{exact:true}).waitFor()
    const second = await webkit.launch()
    try {
      const secondContext = await second.newContext()
      assert.deepEqual(await secondContext.cookies(), [])
      console.log('BROWSER WebKit',second.version(),'fresh context; no cookies')
      const smoke = await secondContext.newPage()
      await smoke.goto(base+'/runs')
      await smoke.getByRole('link',{name:runs[1],exact:true}).press('Enter')
      await detail(smoke,runs[1])
      await smoke.goto(base+'/benchmarks?job='+active)
      await status(smoke,'cancelled')
      await smoke.getByText('Передача журнала завершена.',{exact:true}).waitFor()
      console.log('PASS WebKit: saved Run and terminal job/log drain')
    } finally { await second.close() }
    await start('0.005')
    const failed=await launch(page,preset.preset_id)
    await status(page,'failed')
    await page.getByText('Передача журнала завершена.',{exact:true}).waitFor()
    console.log('DOM runner failure', failed, JSON.stringify(await page.getByRole('alert').allTextContents()))

    const failure = await page.getByRole('alert').allTextContents()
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
    console.log('PASS FEATURE-0669 browser verification')
  } finally { await browser.close() }
})().catch(error=>{console.error(error);process.exitCode=1}).finally(async()=>{
  proxy.closeAllConnections()
  proxy.close()
  await stop()
  if (log !== undefined) fs.closeSync(log)
})
function assertSameCheckout() {
  assert.equal(git('rev-parse','HEAD'),head)
  assert.equal(git('status','--porcelain'),'')
}
