// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
//
// AI 制御の窓口（Kdenlive が待ち受ける MCP サーバー）の疎通試験。Node の標準機能だけで動く。
//
// 使い方（起動中の Kdenlive に対して）:
//   node tools/ai-control-smoke/smoke.mjs [--port 8767] [--ffmpeg <ffmpeg.exe>] [--keep]
//
// 新規プロジェクトを作って編集する。最後に app_quit で Kdenlive を終了する（--keep なら終了しない）。
// 作業用のファイル（素材・保存したプロジェクト）は OS の一時フォルダに作る。

import { execFileSync } from 'node:child_process';
import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync } from 'node:fs';
import { homedir, tmpdir } from 'node:os';
import { join } from 'node:path';

const argv = process.argv.slice(2);
const option = (name, fallback) => {
  const i = argv.indexOf(`--${name}`);
  return i >= 0 && argv[i + 1] ? argv[i + 1] : fallback;
};
const port = Number(option('port', '8767'));
const ffmpeg = option('ffmpeg', 'ffmpeg');
const keep = argv.includes('--keep');
const tokenFile = join(homedir(), '.mcp-debugbridge', 'tokens', `app-kdenlive-${port}.token`);
const endpoint = `http://127.0.0.1:${port}/mcp`;

const results = [];
let sessionId = null;
let nextId = 1;

function record(name, pass, detail = '') {
  results.push({ name, pass, detail });
  console.log(`${pass ? 'PASS' : 'FAIL'}  ${name}${detail ? '  ' + detail : ''}`);
}

let defaultToken = null;

/** options.token: 省略なら読み込んだトークン、null ならトークン無し、文字列ならその値 */
async function post(body, { token = defaultToken, session = sessionId } = {}) {
  const headers = {
    'Content-Type': 'application/json',
    Accept: 'application/json, text/event-stream',
  };
  if (token !== null) headers.Authorization = `Bearer ${token}`;
  if (session) headers['Mcp-Session-Id'] = session;
  const response = await fetch(endpoint, { method: 'POST', headers, body: JSON.stringify(body) });
  const text = await response.text();
  let json = null;
  try {
    json = text ? JSON.parse(text) : null;
  } catch {
    // JSON でない応答は、そのまま text で見る
  }
  return { status: response.status, headers: response.headers, json, text };
}

async function rpc(method, params, options) {
  return post({ jsonrpc: '2.0', id: nextId++, method, params }, options);
}

/** ツールを呼び、{ isError, data(structuredContent), text } を返す */
async function call(name, args = {}) {
  const r = await rpc('tools/call', { name, arguments: args });
  if (r.status !== 200 || !r.json || r.json.error) {
    throw new Error(`${name}: HTTP ${r.status} ${r.text.slice(0, 300)}`);
  }
  const result = r.json.result;
  return {
    isError: !!result.isError,
    data: result.structuredContent ?? {},
    text: (result.content ?? []).map((c) => c.text ?? '').join('\n'),
  };
}

/** 成功するはずのツール。検査関数が文字列を返したら失敗の理由にする */
async function expectOk(label, name, args, check) {
  try {
    const r = await call(name, args);
    if (r.isError) {
      record(label, false, `エラー: ${r.text.slice(0, 300)}`);
      return r;
    }
    const problem = check ? check(r.data, r) : null;
    record(label, !problem, problem ?? '');
    return r;
  } catch (e) {
    record(label, false, String(e.message ?? e));
    return { isError: true, data: {}, text: '' };
  }
}

async function expectError(label, name, args, code) {
  try {
    const r = await call(name, args);
    const ok = r.isError && (!code || r.data.code === code);
    record(label, ok, ok ? `code=${r.data.code}` : `期待: ${code} / 実際: ${r.isError ? r.data.code : '成功してしまった'}`);
    return r;
  } catch (e) {
    record(label, false, String(e.message ?? e));
    return { isError: false, data: {}, text: '' };
  }
}

function makeMedia(dir) {
  const run = (...args) => execFileSync(ffmpeg, ['-y', '-loglevel', 'error', ...args], { stdio: 'inherit' });
  const video = join(dir, 'smoke-av.mp4');
  const audio = join(dir, 'smoke-audio.wav');
  run('-f', 'lavfi', '-i', 'testsrc2=size=1280x720:rate=30:duration=6', '-f', 'lavfi', '-i', 'sine=frequency=440:duration=6',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-shortest', video);
  run('-f', 'lavfi', '-i', 'sine=frequency=660:duration=4', audio);
  return { video, audio };
}

async function main() {
  if (!existsSync(tokenFile)) {
    console.error(`トークンファイルがありません: ${tokenFile}（Kdenlive を起動してください）`);
    process.exit(2);
  }
  const token = readFileSync(tokenFile, 'utf8').trim();
  defaultToken = token;
  const workDir = mkdtempSync(join(tmpdir(), 'kdenlive-ai-smoke-'));
  console.log(`作業フォルダ: ${workDir}`);

  // ---- 認証 ----
  {
    const r = await post({ jsonrpc: '2.0', id: nextId++, method: 'initialize', params: {} }, { token: null, session: null });
    record('トークン無しは 401', r.status === 401, `status=${r.status}`);
    const bad = await post({ jsonrpc: '2.0', id: nextId++, method: 'initialize', params: {} }, { token: 'wrong-token', session: null });
    record('違うトークンは 401', bad.status === 401, `status=${bad.status}`);
  }

  // ---- initialize ----
  {
    const r = await post(
      {
        jsonrpc: '2.0',
        id: nextId++,
        method: 'initialize',
        params: { protocolVersion: '2025-06-18', capabilities: {}, clientInfo: { name: 'ai-control-smoke', version: '1' } },
      },
      { token, session: null },
    );
    sessionId = r.headers.get('mcp-session-id');
    record('initialize', r.status === 200 && !!sessionId && !!r.json?.result?.serverInfo, `status=${r.status} session=${sessionId ? 'あり' : 'なし'}`);
    const n = await post({ jsonrpc: '2.0', method: 'notifications/initialized' }, { token });
    record('notifications/initialized は 202', n.status === 202, `status=${n.status}`);
    const stale = await post({ jsonrpc: '2.0', id: nextId++, method: 'ping' }, { token, session: 'no-such-session' });
    record('未知のセッションは 404', stale.status === 404, `status=${stale.status}`);
    const g = await fetch(endpoint, { method: 'GET', headers: { Authorization: `Bearer ${token}`, Accept: 'text/event-stream', 'Mcp-Session-Id': sessionId } });
    record('GET /mcp は 405（中継サーバーは続行する）', g.status === 405, `status=${g.status}`);
    await g.text();
  }
  // tools/list
  const expectedTools = [
    'kdenlive_status', 'app_quit', 'project_profiles', 'project_new', 'project_open', 'project_save', 'media_import', 'media_add_color',
    'media_list', 'media_info', 'track_list', 'track_add', 'track_mute', 'timeline_insert', 'timeline_move', 'timeline_trim', 'timeline_cut',
    'timeline_delete', 'timeline_speed', 'build_sequence', 'timeline_state', 'guide_add', 'undo', 'redo', 'history', 'batch',
  ];
  {
    const r = await rpc('tools/list', {}, { token });
    const names = (r.json?.result?.tools ?? []).map((t) => t.name);
    const missing = expectedTools.filter((n) => !names.includes(n));
    record('tools/list に基本の編集の全ツールがある', missing.length === 0, missing.length ? `無い: ${missing.join(', ')}` : `${names.length} 件`);
  }

  // ---- 状態・プロファイル ----
  await expectOk('kdenlive_status', 'kdenlive_status', {}, (d) => (d.app?.pid ? null : 'pid が無い'));
  const profiles = await expectOk('project_profiles (1920x1080 60fps)', 'project_profiles', { width: 1920, height: 1080, fps: 60 }, (d) =>
    d.profiles?.length ? null : 'プロファイルが 0 件');

  // ---- プロジェクト ----
  await expectOk('project_new 1920x1080 60fps', 'project_new', { width: 1920, height: 1080, fps: 60, force: true }, (d) =>
    d.width === 1920 && d.height === 1080 && Math.round(d.fps) === 60 ? null : `プロジェクトが想定と違う: ${JSON.stringify(d)}`);
  await expectOk('kdenlive_status (プロジェクトあり)', 'kdenlive_status', {}, (d) => (d.project?.open ? null : 'open でない'));

  // ---- 素材 ----
  const color = await expectOk('media_add_color', 'media_add_color', { color: '#2060c0', duration: 4, name: 'smoke-color' }, (d) =>
    d.bin_id ? null : 'bin_id が無い');
  const media = makeMedia(workDir);
  const imported = await expectOk('media_import (動画+音声)', 'media_import', { paths: [media.video, media.audio] }, (d) =>
    d.clips?.length === 2 && d.clips.every((c) => c.ready) ? null : `読み込み結果が想定と違う: ${JSON.stringify(d).slice(0, 300)}`);
  const clips = imported.data.clips ?? [];
  const avClip = clips.find((c) => c.type === 'av') ?? clips[0];
  const audioClip = clips.find((c) => c.type === 'audio') ?? clips[1];
  await expectOk('media_list', 'media_list', {}, (d) => (d.count >= 3 ? null : `件数 ${d.count}`));
  await expectOk('media_info', 'media_info', { bin_id: avClip?.bin_id }, (d) =>
    d.width && d.height ? null : `解像度が無い: ${JSON.stringify(d)}`);
  await expectError('media_info (無い素材は NOT_FOUND)', 'media_info', { bin_id: '99999' }, 'NOT_FOUND');
  await expectError('media_import (無いファイルは FAILED)', 'media_import', { paths: [join(workDir, 'nothing.mp4')] }, 'FAILED');

  // ---- トラック ----
  const trackList = await expectOk('track_list', 'track_list', {}, (d) => (d.tracks?.length >= 2 ? null : 'トラックが少ない'));
  const videoTrack = trackList.data.tracks?.find((t) => t.type === 'video');
  const audioTrack = trackList.data.tracks?.find((t) => t.type === 'audio');
  const added = await expectOk('track_add (video)', 'track_add', { type: 'video', name: 'smoke-V' }, (d) => (d.track_id >= 0 ? null : 'track_id が無い'));
  await expectOk('track_add (audio)', 'track_add', { type: 'audio', name: 'smoke-A' }, (d) => (d.type === 'audio' ? null : `type=${d.type}`));
  await expectOk('track_mute (無効にする)', 'track_mute', { track_id: added.data.track_id, muted: true }, (d) => (d.disabled ? null : 'disabled でない'));
  await expectOk('track_mute (有効に戻す)', 'track_mute', { track_id: added.data.track_id, muted: false }, (d) => (!d.disabled ? null : 'disabled のまま'));

  // ---- タイムラインの編集 ----
  const fps = 60;
  const ins = await expectOk('timeline_insert (映像+音声)', 'timeline_insert', { bin_id: avClip?.bin_id, track_id: videoTrack?.track_id, position: 0 }, (d) =>
    d.clip_id >= 0 && d.clips?.length >= 1 ? null : `クリップが入っていない: ${JSON.stringify(d).slice(0, 200)}`);
  const first = ins.data.clips?.find((c) => c.track_id === videoTrack?.track_id) ?? ins.data.clips?.[0];
  await expectOk('timeline_insert (in/out 指定・色クリップ)', 'timeline_insert', {
    bin_id: color.data.bin_id, track_id: added.data.track_id, position: 0, in: 0, out: 2,
  }, (d) => (d.clips?.[0]?.duration_frame === 2 * fps ? null : `長さ ${d.clips?.[0]?.duration_frame}`));
  await expectOk('timeline_insert (音声だけ)', 'timeline_insert', {
    bin_id: audioClip?.bin_id, track_id: audioTrack?.track_id, mode: 'audio', position_frame: 0,
  });
  await expectOk('timeline_move', 'timeline_move', { clip_id: first?.clip_id, position: 8 }, (d) =>
    d.clips?.some((c) => c.clip_id === first.clip_id && c.position_frame === 8 * fps) ? null : `位置が違う: ${JSON.stringify(d.clips?.map((c) => c.position_frame))}`);
  await expectOk('timeline_trim (尻)', 'timeline_trim', { clip_id: first?.clip_id, edge: 'end', at: 12 }, (d) =>
    d.clips?.some((c) => c.clip_id === first.clip_id && c.end_frame === 12 * fps) ? null : `end=${d.clips?.map((c) => c.end_frame)}`);
  const cut = await expectOk('timeline_cut', 'timeline_cut', { clip_id: first?.clip_id, position: 10 }, (d) =>
    d.right_clips?.length ? null : '右側のクリップが無い');
  const rightClip = cut.data.right_clips?.find((c) => c.track_id === videoTrack?.track_id) ?? cut.data.right_clips?.[0];
  await expectOk('timeline_speed (2 倍速)', 'timeline_speed', { clip_id: rightClip?.clip_id, speed: 2 }, (d) =>
    d.clips?.some((c) => c.clip_id === rightClip.clip_id && Math.abs(c.speed - 2) < 0.01) ? null : `speed=${d.clips?.map((c) => c.speed)}`);
  await expectOk('timeline_delete', 'timeline_delete', { clip_ids: [rightClip?.clip_id] }, (d) => (d.deleted >= 1 ? null : 'deleted が 0'));
  await expectOk('guide_add', 'guide_add', { position: 3, comment: 'smoke-guide' }, null);

  // ---- build_sequence ----
  await expectOk('build_sequence', 'build_sequence', {
    track_id: added.data.track_id,
    start: 20,
    mode: 'video',
    items: [
      { bin_id: avClip?.bin_id, in: 0, out: 1 },
      { bin_id: color.data.bin_id, in: 0, out: 1 },
      { bin_id: avClip?.bin_id, in: 2, out: 3 },
    ],
  }, (d) => (d.placed?.length === 3 && d.end_frame === 23 * fps ? null : `並びが想定と違う: ${JSON.stringify(d).slice(0, 300)}`));

  // ---- timeline_state ----
  await expectOk('timeline_state', 'timeline_state', {}, (d) => {
    const clipCount = (d.tracks ?? []).reduce((n, t) => n + (t.clips?.length ?? 0), 0);
    if (!d.fps || !d.tracks?.length) return 'fps かトラックが無い';
    if (clipCount < 6) return `クリップが少ない: ${clipCount}`;
    if (!d.guides?.some((g) => g.comment === 'smoke-guide')) return 'ガイドが無い';
    return null;
  });

  // ---- batch（成功 / 失敗で全部取り消し）----
  const before = await call('history', { limit: 50 });
  const stateBefore = await call('timeline_state');
  const countClips = (s) => (s.tracks ?? []).reduce((n, t) => n + (t.clips?.length ?? 0), 0);
  await expectOk('batch (成功は undo 1 回)', 'batch', {
    title: 'まとめて 2 件',
    calls: [
      { tool: 'timeline_insert', arguments: { bin_id: color.data.bin_id, track_id: added.data.track_id, position: 60 } },
      { tool: 'guide_add', arguments: { position: 61, comment: 'batch-guide' } },
    ],
  });
  const afterBatch = await call('history', { limit: 50 });
  record('batch は履歴を 1 件だけ増やす', afterBatch.data.count === (before.data.count ?? 0) + 1, `前=${before.data.count} 後=${afterBatch.data.count}`);
  const stateAfter = await call('timeline_state');
  const failBatch = await call('batch', {
    calls: [
      { tool: 'timeline_insert', arguments: { bin_id: color.data.bin_id, track_id: added.data.track_id, position: 100 } },
      { tool: 'timeline_move', arguments: { clip_id: 999999, position: 0 } },
    ],
  });
  const stateRolled = await call('timeline_state');
  record('batch (途中で失敗したら全部取り消す)', failBatch.isError && countClips(stateRolled.data) === countClips(stateAfter.data),
    `isError=${failBatch.isError} code=${failBatch.data.code} failed_index=${failBatch.data.failed_index} クリップ数 ${countClips(stateAfter.data)} → ${countClips(stateRolled.data)}`);
  record('(参考) batch の前後でクリップが増えた', countClips(stateAfter.data) > countClips(stateBefore.data), `${countClips(stateBefore.data)} → ${countClips(stateAfter.data)}`);

  // ---- undo / redo / history ----
  const hist = await expectOk('history', 'history', { limit: 50 }, (d) => {
    const ai = (d.items ?? d.entries ?? []).filter((e) => e.ai);
    return ai.length >= 5 ? null : `「AI: 」の履歴が少ない: ${ai.length}`;
  });
  const historyItems = hist.data.items ?? hist.data.entries ?? [];
  const allAiTitled = historyItems.filter((e) => e.applied).every((e) => String(e.text ?? e.title ?? '').startsWith('AI: '));
  record('履歴の題名がすべて「AI: 」で始まる', allAiTitled, allAiTitled ? '' : JSON.stringify(historyItems.map((e) => e.text ?? e.title)).slice(0, 400));
  const beforeUndo = countClips((await call('timeline_state')).data);
  await expectOk('undo', 'undo', {}, null);
  const afterUndo = countClips((await call('timeline_state')).data);
  record('undo でクリップ数が減る（batch の 1 件）', afterUndo < beforeUndo, `${beforeUndo} → ${afterUndo}`);
  await expectOk('redo', 'redo', {}, null);
  const afterRedo = countClips((await call('timeline_state')).data);
  record('redo でクリップ数が戻る', afterRedo === beforeUndo, `${afterUndo} → ${afterRedo}`);

  // ---- 保存・未保存の終了 ----
  const saveDir = join(workDir, 'save');
  mkdirSync(saveDir, { recursive: true });
  const projectPath = join(saveDir, 'smoke.kdenlive');
  await expectOk('project_save (名前を付けて保存)', 'project_save', { path: projectPath }, () => (existsSync(projectPath) ? null : 'ファイルが無い'));
  await expectOk('保存後に modified=false', 'kdenlive_status', {}, (d) => (d.project?.modified === false ? null : `modified=${d.project?.modified}`));
  await expectOk('timeline_delete (保存後に変更を作る)', 'timeline_delete', { clip_id: first?.clip_id }, null);
  await expectError('app_quit (未保存は UNSAVED)', 'app_quit', {}, 'UNSAVED');
  await expectOk('project_save (上書き)', 'project_save', {}, null);

  if (!keep) {
    await expectOk('app_quit (保存後は終了)', 'app_quit', {}, null);
    await new Promise((r) => setTimeout(r, 1500));
    let alive = true;
    try {
      await fetch(endpoint, { method: 'POST', headers: { Authorization: `Bearer ${token}` }, body: '{}' });
    } catch {
      alive = false;
    }
    record('終了後は接続できない', !alive, alive ? 'まだ応答する' : '');
  }

  rmSync(workDir, { recursive: true, force: true });
  const failed = results.filter((r) => !r.pass);
  console.log(`\n${results.length - failed.length}/${results.length} 件が合格`);
  if (failed.length) {
    console.log('不合格:');
    for (const f of failed) console.log(`  - ${f.name}  ${f.detail}`);
  }
  process.exit(failed.length ? 1 : 0);
}

main().catch((e) => {
  console.error(e);
  process.exit(3);
});
