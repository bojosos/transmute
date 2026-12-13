// Run in the disposable package created by verify_node_tools.py.
const assert = require('node:assert/strict');
const { spawnSync, fork } = require('node:child_process');
const { once } = require('node:events');
const { watch, promises: fs } = require('node:fs');
const { Worker, isMainThread, parentPort, workerData } = require('node:worker_threads');
const { gzipSync, gunzipSync } = require('node:zlib');

async function checkChildren(bytes) {
  const args = ['two words', "single'quote", '$X; false', ''];
  const cwd = await fs.mkdtemp('Child Directory ');
  const parent = process.cwd();
  const script = "process.stdout.write(JSON.stringify([process.cwd(), process.env.VALUE, process.argv.slice(1)]));" +
    "process.stderr.write('diagnostic'); process.exitCode = 7";
  const result = spawnSync(process.execPath, ['-e', script, '--', ...args], {
    cwd, env: { ...process.env, VALUE: 'from parent' }, encoding: 'utf8',
  });
  assert.equal(result.status, 7);
  assert.equal(result.signal, null);
  assert.equal(result.stderr, 'diagnostic');
  assert.deepEqual(JSON.parse(result.stdout), [parent + '/' + cwd, 'from parent', args]);
  assert.equal(process.cwd(), parent);
  await fs.rmdir(cwd);
  assert.equal(spawnSync('./missing-executable').error.code, 'ENOENT');
  for (const [cwd, code] of [['index.cjs', 'ENOTDIR'], ['missing-directory', 'ENOENT']]) {
    const failed = spawnSync(process.execPath, ['-e', 'process.exit(42)'], { cwd });
    assert.equal(failed.status, null);
    assert.equal(failed.error.code, code);
  }

  const child = fork(__filename, [], { silent: true });
  const chunks = [];
  child.stdout.on('data', chunk => chunks.push(chunk));
  child.stderr.pipe(process.stderr);
  const reply = once(child, 'message');
  const closed = once(child, 'close');
  child.send({ value: 35 });
  child.stdin.end(bytes);
  assert.deepEqual((await reply)[0], { answer: 42 });
  assert.deepEqual(await closed, [0, null]);
  assert.deepEqual(Buffer.concat(chunks), bytes);
}

async function checkWorker() {
  const worker = new Worker(__filename, { workerData: 7 });
  const data = Uint8Array.of(35, 0, 255);
  const reply = once(worker, 'message');
  const exited = once(worker, 'exit');
  worker.postMessage(data, [data.buffer]);
  assert.equal(data.byteLength, 0);
  assert.deepEqual(await reply, [Uint8Array.of(42, 0, 255)]);
  assert.deepEqual(await exited, [0]);
}

async function checkFiles(bytes) {
  const dir = await fs.mkdtemp('watch-');
  const watcher = watch(dir, () => {});
  const file = dir + '/nested/caf\u00e9.bin';
  try {
    await fs.mkdir(dir + '/nested');
    await fs.writeFile(file + '.tmp', gzipSync(bytes));
    await fs.rename(file + '.tmp', file);
    await assert.rejects(fs.writeFile(file, 'overwrite', { flag: 'wx' }), { code: 'EEXIST' });
    assert.deepEqual(gunzipSync(await fs.readFile(file)), bytes);
  } finally {
    watcher.close();
  }
  await fs.rm(dir, { recursive: true });
  await assert.rejects(fs.stat(dir), { code: 'ENOENT' });
}

async function main() {
  assert.equal(process.platform, 'darwin');
  assert.equal(process.arch, 'arm64');
  assert.throws(() => require('@alchemy/offline-example/private'), { code: 'ERR_PACKAGE_PATH_NOT_EXPORTED' });
  const bytes = Buffer.from([0, 255, 13, 10, 224]);
  await checkChildren(bytes);
  await checkWorker();
  await checkFiles(bytes);
  console.log('Node compatibility checks passed');
}

if (!isMainThread) {
  parentPort.once('message', data => {
    data[0] += workerData;
    parentPort.postMessage(data, [data.buffer]);
  });
} else if (process.send) {
  const add = require('@alchemy/offline-example');
  process.stdin.pipe(process.stdout);
  process.once('message', msg => process.send({ answer: add(msg.value) }, () => process.disconnect()));
} else {
  main().catch(error => { console.error(error); process.exitCode = 1; });
}
