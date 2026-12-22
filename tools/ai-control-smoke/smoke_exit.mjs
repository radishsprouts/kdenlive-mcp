// app_quit の後の状態の試験（smoke.mjs と smoke_tts.mjs から呼ぶ）: プロセスが消えたか、終了の処理で落ちていないか、
// 呼び出しの記録（src/aicontrol/calllog.h）に終了の印が残ったか。
import { existsSync, readdirSync, readFileSync } from 'node:fs';
import { homedir } from 'node:os';
import { join } from 'node:path';

const EXIT_TIMEOUT_MS = 60_000;

function alive(pid) {
  try {
    process.kill(pid, 0);
    return true;
  } catch (e) {
    return e.code === 'EPERM';
  }
}

function dumpsOf(pid) {
  const dir = join(process.env.LOCALAPPDATA ?? '', 'CrashDumps');
  return existsSync(dir) ? readdirSync(dir).filter((n) => /^kdenlive\.exe/i.test(n) && n.endsWith(`.${pid}.dmp`)) : [];
}

export function callLogPath(port) {
  return join(homedir(), '.mcp-debugbridge', 'app-calls', `app-kdenlive-${port}.jsonl`);
}

export function readCallLog(port) {
  const file = callLogPath(port);
  return existsSync(file) ? readFileSync(file, 'utf8').split('\n').filter(Boolean).map((l) => JSON.parse(l)) : [];
}

/** app_quit を呼び、プロセスが消えるまで待って確かめる */
export async function quitAndCheck({ expectOk, record, port }) {
  const quit = await expectOk('app_quit (pid を返す)', 'app_quit', {}, (d) => (Number.isInteger(d.pid) && d.pid > 0 ? null : JSON.stringify(d)));
  const pid = quit.data.pid;
  if (!pid) return;
  const started = Date.now();
  while (alive(pid) && Date.now() - started < EXIT_TIMEOUT_MS) await new Promise((r) => setTimeout(r, 100));
  record('app_quit の後にプロセスが消える', !alive(pid), `${((Date.now() - started) / 1000).toFixed(1)} 秒`);
  const dumps = dumpsOf(pid);
  // スレッドの終わりの例外（アプリは続くが、ダンプを書く間 10 秒ほど固まる）も、同じ pid のダンプとして残る
  record('起動から終了までに、落ちた記録（ダンプ）が無い', dumps.length === 0, dumps.join(', '));
  const log = readCallLog(port);
  record('呼び出しの記録に、起動の pid・app_quit・終了の印が残る',
    log[0]?.event === 'start' && log[0].pid === pid && log.some((e) => e.event === 'call' && e.tool === 'app_quit') && log.at(-1)?.event === 'quit',
    JSON.stringify(log.at(-1)));
}
