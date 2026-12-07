// RES-R2: face_core deletes a resident through `traffic_admin residents purge`,
// and its logs carry no name and no photo directory.
//   node tests/test_face_core_bridge.js        (run from the repo root)
'use strict'

const assert = require('assert')
const fs = require('fs')
const path = require('path')
const childProcess = require('child_process')

let checks = 0
let failed = 0
function check(condition, message) {
  checks += 1
  if (!condition) {
    failed += 1
    console.log(`  FAIL: ${message}`)
  }
}

// Mock execFile BEFORE the module under test destructures it.
const calls = []
let nextResult = null
childProcess.execFile = (bin, argv, options, callback) => {
  calls.push({ bin, argv, options })
  const result = nextResult || { err: null, stdout: '', stderr: '' }
  setImmediate(() => callback(result.err, result.stdout, result.stderr))
  return {}
}

process.env.FACE_RECOG_ROOT = '/opt/face_recog_app'
process.env.FACE_RESIDENT_DB = '/opt/face_recog_app/db/residents.db'
delete process.env.RESIDENT_PURGE_LEGACY
const { deleteResident } = require('../deploy/face_core/enroll_bridge.js')

async function main() {
  // 1. success: one command, numbers back, argv is an array (no shell).
  calls.length = 0
  nextResult = {
    err: null,
    stdout: 'noise\n' + JSON.stringify({
      ok: true, resident_id: 12, transactions: 3, max_rows_per_tx: 4,
      stores: {
        'S1.residents': { deleted: 1, nulled: 0, files: 0 },
        'S4.cabin_faces': { deleted: 0, nulled: 0, files: 2 },
        'S7.face_images': { deleted: 0, nulled: 2, files: 3 },
      },
    }) + '\n',
  }
  let result = await deleteResident({ extId: 'NV-0042' })
  check(result.ok === true && result.deleted === 1 && result.images_removed === 5 && result.ext_id === 'NV-0042',
    'success carries ok, deleted=1 and the image count')
  check(calls.length === 1 && calls[0].bin === path.join('/opt/face_recog_app', 'traffic_admin'), 'runs traffic_admin from the app root')
  const argv = calls[0].argv.join(' ')
  check(/residents purge --ext-id NV-0042 /.test(argv) && argv.includes('--yes') && argv.includes('--json'),
    'argv: residents purge --ext-id ... --yes --json')
  check(Array.isArray(calls[0].argv) && calls[0].options.cwd === '/opt/face_recog_app', 'argv array and cwd are set')
  check(!JSON.stringify(result).includes('/opt/'), 'the result carries no path')

  // 2. unsafe ids never reach a process.
  calls.length = 0
  for (const bad of ["x'; DROP TABLE residents;--", '../etc', 'a b', '', null, undefined]) {
    result = await deleteResident({ extId: bad })
    check(result.ok === false && (result.error === 'invalid_ext_id' || result.error === 'no_ext_id'),
      `rejects ${JSON.stringify(bad)}`)
  }
  check(calls.length === 0, 'no process was spawned for a bad id')

  // 3. failures are reported, the caller keeps the Mongo document and can retry.
  nextResult = { err: Object.assign(new Error('boom'), { code: 1 }), stdout: '{"ok":false}\n' }
  result = await deleteResident({ extId: 'NV-1' })
  check(result.ok === false && /^purge_error:1$/.test(result.error), 'a failing purge is reported as not ok')
  nextResult = { err: Object.assign(new Error('t'), { killed: true }), stdout: '' }
  result = await deleteResident({ extId: 'NV-1' })
  check(result.ok === false && result.error === 'timeout', 'a timeout is reported')
  nextResult = { err: null, stdout: 'not json' }
  result = await deleteResident({ extId: 'NV-1' })
  check(result.ok === false && result.error === 'purge_failed', 'unparseable output is a failure, not a success')

  // 4. the legacy path is opt-in only.
  process.env.RESIDENT_PURGE_LEGACY = '1'
  calls.length = 0
  nextResult = { err: null, stdout: '1\n' }
  result = await deleteResident({ extId: 'NV-2' })
  check(calls.length === 1 && calls[0].bin.endsWith('sqlite3') && result.ok === true && result.deleted === 1,
    'RESIDENT_PURGE_LEGACY=1 still uses the old single-table delete')
  delete process.env.RESIDENT_PURGE_LEGACY

  // 5. AC-RES-2 (static): face_core never logs a name or a photo directory.
  const source = fs.readFileSync(path.join(__dirname, '..', 'deploy', 'face_core', 'face_core.js'), 'utf8')
  const logLines = source.split('\n').filter((line) => /console\.(log|error|warn|info)\(/.test(line))
  const forbidden = [/\.name\b/, /\$\{dir\}/, /face_link/, /savedPath/, /oldDir/]
  const leaks = logLines.filter((line) => forbidden.some((re) => re.test(line)))
  check(leaks.length === 0, `no console line mentions a name or a photo directory (${leaks.length} offending)`)
  check(logLines.some((line) => line.includes('[FACE] xoa id=')), 'the delete log line is numeric')
  const bridge = fs.readFileSync(path.join(__dirname, '..', 'deploy', 'face_core', 'enroll_bridge.js'), 'utf8')
  check(!/console\./.test(bridge), 'enroll_bridge.js does not log at all')

  console.log(`\n[test_face_core_bridge] ${checks} checks, ${failed} failed`)
  process.exit(failed ? 1 : 0)
}

main().catch((error) => {
  console.error('test crashed:', error.message)
  process.exit(2)
})
