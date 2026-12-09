// The front end's data layer (src/app/services/catalog.ts over src/app/remote) against a real `sql <db> --listen`:
// starts the binary itself, then runs what every tab does, schema, browse with sort and filters, edits that stay
// pending until written, pragmas and the dump, with only the SQL WebSocket route between them.
//   node scripts/e2e.mjs path/to/sql
import { build } from 'esbuild';
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import assert from 'node:assert/strict';
import { fileURLToPath } from 'node:url';

const root = path.join(path.dirname(fileURLToPath(import.meta.url)), '..');
const binary = process.argv[2];
assert(binary, 'usage: node scripts/e2e.mjs path/to/sql');

const bundle = await build({
  stdin: {
    contents: "export * from './src/app/remote/index.ts'; export * as catalog from './src/app/services/catalog.ts'; export * as storage from './src/app/services/storage.ts';",
    resolveDir: root,
    loader: 'ts',
  },
  bundle: true,
  write: false,
  format: 'esm',
  platform: 'node',
});
const { SqlSocket, SocketError, ErrorCode, Catalog, catalog, storage } = await import('data:text/javascript;base64,' + Buffer.from(bundle.outputFiles[0].text).toString('base64'));

const freePort = () =>
  new Promise(resolve => {
    const probe = net.createServer().listen(0, '127.0.0.1', () => {
      const { port } = probe.address();
      probe.close(() => resolve(port));
    });
  });

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'sql-e2e-'));
const file = path.join(dir, 'e2e.sqldb');
const port = await freePort();
const token = 's3cret';
const server = spawn(binary, [file, '--listen', String(port), '--token', token], { stdio: ['ignore', 'pipe', 'inherit'] });
let exited = null;
server.on('exit', code => (exited = code));
await new Promise((resolve, reject) => {
  server.stdout.once('data', resolve);
  server.on('exit', code => reject(new Error(`the server exited with ${code}`)));
});

const finish = code => {
  server.kill('SIGTERM');
  // Windows cannot remove the database until the server is gone, so retry.
  fs.rmSync(dir, { recursive: true, force: true, maxRetries: 20, retryDelay: 100 });
  process.exit(code);
};
process.on('uncaughtException', e => {
  console.error(e);
  finish(1);
});
process.on('unhandledRejection', e => {
  console.error(e);
  finish(1);
});

const url = `ws://127.0.0.1:${port}/api/v1/ws/sql`;
const ok = what => console.log(`${what}: ok`);

// A token is needed, and the page presents it in its first message.
await assert.rejects(new SqlSocket(url, { pingMs: 0 }).connect(), e => e instanceof SocketError && e.code === ErrorCode.PermissionDenied);
ok('the route refuses a client without the token');
const socket = new SqlSocket(url, { token, pingMs: 0 });
await socket.connect();
assert.match(socket.welcome.server, /^sql\//);
assert.equal(socket.welcome.readOnly, false);
const conn = {
  exec: (sql, params, options) => socket.exec(sql, params, options),
  describe: (what, name) => socket.describe(what, name),
};
const run = sql => conn.exec(sql);
const rows = async sql => catalog.rowsOf(await conn.exec(sql));

// ---- a schema to work on
await run(`CREATE TABLE person(id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER, note TEXT);
           CREATE TABLE pair(a TEXT, b INTEGER, v TEXT, PRIMARY KEY(a, b)) WITHOUT ROWID;
           CREATE TABLE typed(i INTEGER, r REAL, t TEXT, b BLOB) STRICT;
           CREATE VIEW adults AS SELECT id, name FROM person WHERE age >= 18;
           CREATE INDEX person_name ON person(name, age);
           CREATE TRIGGER person_added AFTER INSERT ON person BEGIN SELECT 1; END;`);
await run("INSERT INTO person(name, age, note) VALUES ('Ada', 36, 'first'), ('Bob', 17, NULL), ('Cyd', 52, 'third')");
await run('COMMIT');
ok('a schema, written');

// ---- facts and schema
const facts = await catalog.loadFacts(conn);
assert.equal(fs.realpathSync(facts.path), fs.realpathSync(file));
assert(facts.functions.includes('count') && facts.functions.includes('lower'));
ok('path and function names');

const schema = await catalog.loadSchema(conn);
assert.deepEqual(schema.tables.map(t => t.name).sort(), ['pair', 'person', 'typed']);
const person = schema.tables.find(t => t.name === 'person');
assert.deepEqual(person.columns.map(c => [c.name, c.type, c.primaryKey, c.notNull]), [
  ['id', 'INTEGER', true, false],
  ['name', 'TEXT', false, true],
  ['age', 'INTEGER', false, false],
  ['note', 'TEXT', false, false],
]);
assert.equal(person.columns[0].affinity, 'INTEGER');
assert.match(person.sql, /CREATE TABLE person/);
assert.equal(schema.tables.find(t => t.name === 'pair').withoutRowid, true);
assert.equal(schema.tables.find(t => t.name === 'typed').strict, true);
assert.deepEqual(schema.views.map(v => [v.name, v.columns.map(c => c.name)]), [['adults', ['id', 'name']]]);
assert.deepEqual(schema.indexes.map(i => [i.name, i.table, i.columns]), [['person_name', 'person', ['name', 'age']]]);
assert.deepEqual(schema.triggers.map(t => [t.name, t.table]), [['person_added', 'person']]);
ok('the schema');

// ---- browse
let page = await catalog.browse(conn, { table: 'person', offset: 0, limit: 100, sort: [], filters: {} }, false);
assert.equal(page.total, 3);
assert.deepEqual(page.rows, [[1, 'Ada', 36, 'first'], [2, 'Bob', 17, null], [3, 'Cyd', 52, 'third']]);
assert.deepEqual(page.keys, [[1], [2], [3]]);
assert.equal(page.editable, true);
page = await catalog.browse(conn, { table: 'PERSON', offset: 1, limit: 1, sort: [{ column: 'age', descending: true }], filters: {} }, false);
assert.deepEqual(page.rows, [[1, 'Ada', 36, 'first']]);
assert.equal(page.total, 3);
page = await catalog.browse(conn, { table: 'person', offset: 0, limit: 10, sort: [], filters: { age: '>=18', name: 'y' } }, false);
assert.deepEqual(page.rows.map(r => r[1]), ['Cyd']);
page = await catalog.browse(conn, { table: 'person', offset: 0, limit: 10, sort: [], filters: { note: '=null' } }, false);
assert.deepEqual(page.rows.map(r => r[1]), ['Bob']);
page = await catalog.browse(conn, { table: 'adults', offset: 0, limit: 10, sort: [], filters: {} }, false);
assert.equal(page.view, true);
assert.equal(page.editable, false);
assert.equal(page.total, 2);
await assert.rejects(catalog.browse(conn, { table: 'missing', offset: 0, limit: 1, sort: [], filters: {} }, false), /no such table/);
ok('browse: pages, sort, filters, views');

// ---- edits stay pending until written
assert.equal((await run('SELECT 1')).done.inTransaction, false);
await catalog.insertRow(conn, 'person', { name: 'Dee', age: 29 }, false);
assert.equal((await run('SELECT 1')).done.inTransaction, true, 'an edit opens a pending transaction');
await catalog.updateRow(conn, 'person', [1], { note: 'edited', age: { type: 'integer', value: '37' } }, false);
await catalog.deleteRows(conn, 'person', [[2]], false);
page = await catalog.browse(conn, { table: 'person', offset: 0, limit: 100, sort: [], filters: {} }, false);
assert.deepEqual(page.rows.map(r => r.slice(1)), [['Ada', 37, 'edited'].slice(0, 2).concat(['edited']), ['Cyd', 52, 'third'], ['Dee', 29, null]].map(r => r));
await assert.rejects(catalog.updateRow(conn, 'person', [99], { name: 'x' }, false), /no longer exists/);
await run('ROLLBACK');
page = await catalog.browse(conn, { table: 'person', offset: 0, limit: 100, sort: [], filters: {} }, false);
assert.equal(page.total, 3, 'reverted');
assert.equal((await run('SELECT 1')).done.inTransaction, false);
await catalog.insertRow(conn, 'person', { name: 'Eve' }, false);
await run('COMMIT');
assert.equal((await rows("SELECT count(*) FROM person WHERE name = 'Eve'"))[0][0], 1);
ok('insert, update, delete; revert; write');

// a failed constraint leaves nothing half done
await assert.rejects(catalog.insertRow(conn, 'person', { name: null }, false), e => /NOT NULL|constraint/i.test(e.message));
assert.equal((await run('SELECT 1')).done.inTransaction, false);
ok('a refused edit leaves nothing pending');

// WITHOUT ROWID: rows are addressed by their key
await catalog.insertRow(conn, 'pair', { a: 'x', b: 1, v: 'one' }, false);
await catalog.insertRow(conn, 'pair', { a: 'x', b: 2, v: 'two' }, false);
page = await catalog.browse(conn, { table: 'pair', offset: 0, limit: 10, sort: [], filters: {} }, false);
assert.deepEqual(page.keys, [['x', 1], ['x', 2]]);
await catalog.updateRow(conn, 'pair', ['x', 2], { v: 'deux' }, false);
await catalog.deleteRows(conn, 'pair', [['x', 1]], false);
page = await catalog.browse(conn, { table: 'pair', offset: 0, limit: 10, sort: [], filters: {} }, false);
assert.deepEqual(page.rows, [['x', 2, 'deux']]);
await run('COMMIT');
ok('a WITHOUT ROWID table');

// values: integers beyond a double, reals, blobs
await run("INSERT INTO typed VALUES (9223372036854775807, 2.5, 'é', x'00ff10')");
await run('COMMIT');
page = await catalog.browse(conn, { table: 'typed', offset: 0, limit: 10, sort: [], filters: {} }, false);
assert.deepEqual(page.rows[0].slice(0, 3), [{ type: 'integer', value: '9223372036854775807' }, 2.5, 'é']);
assert.deepEqual(page.rows[0][3], { type: 'blob', size: 3, value: '00ff10' });
await catalog.updateRow(conn, 'typed', page.keys[0], { i: { type: 'integer', value: '-9223372036854775808' } }, false);
assert.equal((await rows('SELECT i FROM typed'))[0][0].value, '-9223372036854775808');
await assert.rejects(catalog.updateRow(conn, 'typed', page.keys[0], { b: page.rows[0][3] }, false), /cannot be sent back/);
await run('ROLLBACK');
ok('integers beyond a double, blobs');

// ---- pragmas
let pragmas = await catalog.loadPragmas(conn, false);
const byName = Object.fromEntries(pragmas.map(p => [p.name, p]));
assert.equal(byName.foreign_keys.kind, 'boolean');
assert.equal(byName.page_size.readOnly, true);
await catalog.setPragma(conn, 'user_version', 7, false, false);
pragmas = await catalog.loadPragmas(conn, false);
assert.equal(pragmas.find(p => p.name === 'user_version').value, 7);
await catalog.setPragma(conn, 'foreign_keys', 1, false, false);
assert.equal((await catalog.loadPragmas(conn, false)).find(p => p.name === 'foreign_keys').value, 1);
ok('pragmas');

// ---- dump
const script = await catalog.dump(conn);
assert(script.startsWith('BEGIN TRANSACTION;\n') && script.endsWith('COMMIT;\n'));
assert.match(script, /CREATE TABLE person/);
assert.match(script, /INSERT INTO "person"\("id","name","age","note"\) VALUES\(1,'Ada',36,'first'\);/);
assert.match(script, /CREATE INDEX person_name/);
// the script rebuilds the database
const copy = path.join(dir, 'copy.sqldb');
await new Promise((resolve, reject) => {
  const restore = spawn(binary, [copy, '-i'], { stdio: ['pipe', 'ignore', 'inherit'] });
  restore.on('exit', code => (code === 0 ? resolve() : reject(new Error(`restore exited with ${code}`))));
  restore.stdin.end(script);
});
const check = await new Promise(resolve => {
  let out = '';
  const reader = spawn(binary, [copy, '-c', 'SELECT count(*) FROM person', '--mode', 'list'], { stdio: ['ignore', 'pipe', 'inherit'] });
  reader.stdout.on('data', d => (out += d));
  reader.on('exit', () => resolve(out.trim()));
});
assert.match(check, /\b4\b/);
ok('the dump rebuilds the database');

// ---- the store underneath (the Visualize tab)
await run('CREATE TABLE wide(id INTEGER PRIMARY KEY, who TEXT, blob BLOB)');
await run('CREATE INDEX wide_who ON wide(who)');
await run("WITH RECURSIVE c(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM c WHERE n < 3000) INSERT INTO wide SELECT n, 'person ' || (n % 40), randomblob(20) FROM c");
await run("INSERT INTO wide VALUES (100000, 'big', randomblob(30000))");
await run('COMMIT');
await run('DELETE FROM wide WHERE id % 5 = 0 AND id < 100000');
await run('COMMIT');

const stats = await storage.loadStats(conn);
assert.equal(stats.page_size, 4096);
const trees = await storage.loadTrees(conn);
const runs = await storage.loadMap(conn);
const meta = await storage.loadMeta(conn);
const free = await storage.loadFree(conn);

// the map covers every page once, and agrees with the trees and the counters
let next = 0;
const byKind = {};
const perTree = {};
for (const r of runs) {
  assert.equal(r.first, next, 'runs are consecutive');
  next += r.count;
  byKind[r.kind] = (byKind[r.kind] ?? 0) + r.count;
  if (r.tree !== null) {
    perTree[`${r.tree}:${r.kind}`] = (perTree[`${r.tree}:${r.kind}`] ?? 0) + r.count;
  }
}
assert.equal(next, stats.used_pages);
assert.equal(byKind.meta, 2);
assert.equal(byKind.free ?? 0, stats.free_pages);
assert.equal(byKind.unknown ?? 0, 0);
for (const t of trees) {
  assert.equal(perTree[`${t.id}:branch`] ?? 0, t.branchPages, `branch pages of ${t.name}`);
  assert.equal(perTree[`${t.id}:leaf`] ?? 0, t.leafPages, `leaf pages of ${t.name}`);
  assert.equal((perTree[`${t.id}:overflow`] ?? 0) + (perTree[`${t.id}:overflow-continued`] ?? 0), t.overflowPages, `overflow pages of ${t.name}`);
}
assert.equal(free.reduce((n, e) => n + e.pages, 0), stats.free_pages);
assert.equal(meta.filter(m => m.current).length, 1);
assert(meta.every(m => m.valid && m.checksum === m.computedChecksum));
ok('the map, the trees and the counters agree');

// walk the "wide" table from its root: every page's hash is good and the counts add up
const wide = trees.find(t => t.object === 'wide');
assert.equal(wide.kind, 'table');
const widx = trees.find(t => t.object === 'wide_who');
assert.equal(widx.kind, 'index');
assert.equal(widx.parent, 'wide');
async function walk(tree) {
  let pages = 0, entries = 0, bigValues = 0;
  const stack = [tree.root];
  while (stack.length) {
    const pg = stack.pop();
    const page = await storage.loadPage(conn, pg);
    assert(page.hashOk && page.headerOk, `page ${pg} is sound`);
    pages++;
    const nodes = await storage.loadNodes(conn, pg, tree.kind);
    assert.equal(nodes.length, page.nkeys);
    if (page.kind === 'branch') {
      assert.equal(nodes.reduce((n, x) => n + x.count, 0), page.entries);
      const kids = await storage.loadChildren(conn, pg);
      assert.deepEqual(kids.map(k => k.pgno), nodes.map(n => n.child));
      stack.push(...nodes.map(n => n.child));
    } else {
      entries += nodes.length;
      for (const n of nodes) {
        if (n.big) {
          bigValues++;
          const run = await storage.loadPage(conn, n.overflow);
          assert.equal(run.kind, 'overflow');
          assert(run.hashOk && run.runPages >= 8);
          const { bytes, pages: shown } = await storage.loadBytes(conn, n.overflow);
          assert.equal(bytes.length, shown * 4096);
        }
      }
    }
  }
  return { pages, entries, bigValues };
}
const w = await walk(wide);
assert.equal(w.entries, wide.entries);
assert.equal(w.pages, wide.branchPages + wide.leafPages);
assert.equal(w.bigValues, 1);
const wi = await walk(widx);
assert.equal(wi.entries, widx.entries);
ok('every page of a table and an index is sound, and its counts add up');

// decoded keys and rows
let leaf = wide.root;
while ((await storage.loadPage(conn, leaf)).kind === 'branch') {
  leaf = (await storage.loadNodes(conn, leaf, 'table'))[0].child;
}
const items = await storage.loadNodes(conn, leaf, 'table');
assert.equal(items[0].rowid, 1);
assert.match(items[0].rowText, /^\(NULL, 'person 1', X'[0-9A-F]{40}'\)$/);
let idxLeaf = widx.root;
while ((await storage.loadPage(conn, idxLeaf)).kind === 'branch') {
  idxLeaf = (await storage.loadNodes(conn, idxLeaf, 'index'))[0].child;
}
const entries = await storage.loadNodes(conn, idxLeaf, 'index');
assert.match(entries[0].keyText, /^\('big', rowid 100000\)$/);
ok('keys and rows are decoded');

const report = await storage.runCheck(conn);
assert.equal(report.ok, true);
assert(report.pagesChecked > 40 && report.pagesChecked <= stats.used_pages, JSON.stringify({ checked: report.pagesChecked, used: stats.used_pages }));
ok('the integrity check passes');
await assert.rejects(storage.loadPage(conn, 99999999), /beyond the last page/);
await assert.rejects(storage.loadPage(conn, 1.5), /bad page number/);
ok('bad page numbers are refused');

// ---- every result set of a batch, and its messages (the Transact-SQL and the PostgreSQL builds have batches)
const info = await (await fetch(`http://127.0.0.1:${port}/api/v1/server`)).json();
assert.equal(info.tds, null);
if (info.dialect === 'mssql') {
  const all = await socket.execAll("PRINT 'first'; SELECT 1 AS a UNION ALL SELECT 2; PRINT 'second'; SELECT N'x' AS b");
  assert.deepEqual(all.views.map(v => [v.columns, v.rowCount]), [[['a'], 2], [['b'], 1]]);
  assert.deepEqual(all.done.messages, ['first', 'second']);
  assert.equal(all.view, all.views[1]);
  ok('a batch gives every result set and its messages');
} else if (info.dialect === 'postgresql') {
  const all = await socket.execAll("DO $$ BEGIN RAISE NOTICE 'first;'; END $$; SELECT 1 AS a; SELECT 2 AS b");
  assert.deepEqual(all.views.map(v => [v.columns, v.rowCount]), [[['a'], 1], [['b'], 1]]);
  assert.deepEqual(all.done.messages, ['first;']);
  assert.equal(all.view, all.views[1]);
  ok('a batch with a DO block gives every result set and its notices');
} else {
  assert.equal(info.dialect, 'sqlite');
  const one = await socket.execAll('SELECT 1 AS a; SELECT 2 AS b');
  assert.deepEqual(one.views.map(v => v.columns), [['b']]);
  ok('execAll gives the result of the last statement');
}

// ---- the old JSON API is gone
const response = await fetch(`http://127.0.0.1:${port}/api/info`);
assert.equal(response.status, 404);
ok('no JSON API');

socket.close();
assert.equal(exited, null, 'the server is still running');
console.log('all ok');
finish(0);
