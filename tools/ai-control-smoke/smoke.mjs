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
import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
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
    // タイトルと効果
    'title_add', 'transition_add', 'effect_available', 'effect_add', 'effect_set', 'effect_list', 'effect_remove', 'fade', 'audio_volume',
    'subtitle_import', 'subtitle_add', 'subtitle_edit', 'subtitle_remove', 'subtitle_list', 'subtitle_style',
  ];
  {
    const r = await rpc('tools/list', {}, { token });
    const names = (r.json?.result?.tools ?? []).map((t) => t.name);
    const missing = expectedTools.filter((n) => !names.includes(n));
    record('tools/list に全ツールがある', missing.length === 0, missing.length ? `無い: ${missing.join(', ')}` : `${names.length} 件`);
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
  const seq = await expectOk('build_sequence', 'build_sequence', {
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

  // ================= タイトルと効果: タイトル・トランジション・エフェクト・フェード・音量・字幕 =================
  const histCount = async () => (await call('history', { limit: 1 })).data.count;
  const stateOf = async () => (await call('timeline_state')).data;
  const allClips = (s) => (s.tracks ?? []).flatMap((t) => (t.clips ?? []).map((c) => ({ ...c, track_id: c.track_id ?? t.track_id })));
  const v2 = added.data.track_id;

  // ---- タイトル ----
  const t0 = await histCount();
  const t1 = await expectOk('title_add lower_third (サブテキスト付き)', 'title_add', {
    text: 'テスト太郎', subtext: '日本語のタイトル', style: 'lower_third', track_id: v2, position: 30, duration: 3,
  }, (d) => (d.clip_id >= 0 && d.bin_id && d.style === 'lower_third' ? null : `戻り値が想定と違う: ${JSON.stringify(d).slice(0, 300)}`));
  record('title_add は取り消し 1 回で戻せる（履歴が増える）', (await histCount()) > t0, `前=${t0} 後=${await histCount()}`);
  record('title_add の既定フォントは Noto Sans JP（無ければ代替）', typeof t1.data.font === 'string' && t1.data.font.length > 0, `font=${t1.data.font}`);
  await expectOk('title_add center_big', 'title_add', { text: '大きな見出し', style: 'center_big', track_id: v2, position: 36, duration: 2 },
    (d) => (d.clip_id >= 0 ? null : 'clip_id が無い'));
  await expectOk('title_add caption_band (個別指定で上書き)', 'title_add', {
    text: '帯のテロップ', style: 'caption_band', track_id: v2, position: 40, duration: 2, color: '#ffe000', bold: false, font_size: 60, align: 'center',
  }, (d) => (d.clip_id >= 0 ? null : 'clip_id が無い'));
  const stTitle = await stateOf();
  record('title_add のクリップがタイムラインにある', allClips(stTitle).some((c) => c.clip_id === t1.data.clip_id), `clip_id=${t1.data.clip_id}`);
  await expectError('title_add (映像でないトラックは拒否)', 'title_add', { text: 'x', track_id: audioTrack?.track_id, position: 50 }, 'BAD_ARGUMENT');
  await expectError('title_add (text が空は拒否)', 'title_add', { text: '', track_id: v2, position: 50 }, 'BAD_ARGUMENT');
  await expectError('title_add (無いトラックは NOT_FOUND)', 'title_add', { text: 'x', track_id: 999999, position: 50 }, 'NOT_FOUND');
  await expectError('title_add (style 不正は拒否)', 'title_add', { text: 'x', track_id: v2, position: 50, style: 'nothing' }, 'BAD_ARGUMENT');

  // ---- トランジション ----
  const seqIds = (seq.data.placed ?? []).map((p) => p.clip_id);
  const tr0 = await histCount();
  await expectOk('transition_add mix (同じトラックの隣り合うクリップ)', 'transition_add', { kind: 'mix', clip_id: seqIds[0], side: 'end', duration: 0.25 },
    (d) => (d.kind === 'mix' ? null : JSON.stringify(d).slice(0, 200)));
  record('transition_add mix は履歴を 1 件だけ増やす', (await histCount()) === tr0 + 1, `前=${tr0} 後=${await histCount()}`);
  await expectError('transition_add mix (もう付いている所は拒否)', 'transition_add', { kind: 'mix', clip_id: seqIds[0], side: 'end', duration: 0.25 }, 'FAILED');
  await expectError('transition_add mix (隣が無い端は拒否)', 'transition_add', { kind: 'mix', clip_id: seqIds[2], side: 'end' }, 'BAD_ARGUMENT');
  await expectError('transition_add mix (無いクリップは NOT_FOUND)', 'transition_add', { kind: 'mix', clip_id: 999999 }, 'NOT_FOUND');
  const tr1 = await histCount();
  await expectOk('transition_add composition (トラックをまたぐ)', 'transition_add', { kind: 'composition', track_id: v2, type: 'dissolve', position: 0.5, duration: 1 },
    (d) => (d.composition_id >= 0 ? null : `composition_id が無い: ${JSON.stringify(d).slice(0, 200)}`));
  record('transition_add composition は履歴を 1 件だけ増やす', (await histCount()) === tr1 + 1, `前=${tr1} 後=${await histCount()}`);
  await expectError('transition_add composition (無い種類は拒否)', 'transition_add', { kind: 'composition', track_id: v2, type: 'nothing', position: 3, duration: 1 }, 'BAD_ARGUMENT');
  await expectError('transition_add (kind 不正は拒否)', 'transition_add', { kind: 'zzz' }, 'BAD_ARGUMENT');

  // ---- エフェクト ----
  await expectOk('effect_available (video, brightness)', 'effect_available', { query: 'brightness', type: 'video' },
    (d) => (d.effects?.some((e) => e.effect_id === 'brightness') ? null : `brightness が無い: ${JSON.stringify(d.effects?.map((e) => e.effect_id)).slice(0, 200)}`));
  await expectOk('effect_available (audio)', 'effect_available', { type: 'audio', limit: 20 }, (d) => (d.count > 0 ? null : '音声エフェクトが 0 件'));
  const fx0 = await histCount();
  const fxAdd = await expectOk('effect_add (クリップへ brightness)', 'effect_add', { clip_id: first?.clip_id, effect_id: 'brightness' },
    (d) => (d.effect?.effect_id === 'brightness' ? null : JSON.stringify(d).slice(0, 300)));
  record('effect_add は履歴を 1 件だけ増やす', (await histCount()) === fx0 + 1, `前=${fx0} 後=${await histCount()}`);
  const fxIndex = fxAdd.data.effect?.index ?? 0;
  await expectOk('effect_list (クリップ)', 'effect_list', { clip_id: first?.clip_id }, (d) =>
    d.effects?.some((e) => e.effect_id === 'brightness') ? null : `brightness が無い: ${JSON.stringify(d).slice(0, 300)}`);
  const fx1 = await histCount();
  const fxSet = await expectOk('effect_set (数値で level を変える)', 'effect_set', { clip_id: first?.clip_id, index: fxIndex, params: { level: 0.5 } },
    (d) => (d.effect?.params?.some((p) => p.name === 'level' && /0\.5/.test(String(p.value))) ? null : `level が 0.5 になっていない: ${JSON.stringify(d.effect?.params).slice(0, 300)}`));
  record('effect_set は履歴を増やす', (await histCount()) > fx1, `前=${fx1} 後=${await histCount()}`);
  await expectError('effect_set (無いパラメーターは NOT_FOUND)', 'effect_set', { clip_id: first?.clip_id, index: fxIndex, params: { nothing: 1 } }, 'NOT_FOUND');
  await expectError('effect_add (無い effect_id は NOT_FOUND)', 'effect_add', { clip_id: first?.clip_id, effect_id: 'nothing-effect' }, 'NOT_FOUND');
  await expectError('effect_add (対象なしは拒否)', 'effect_add', { effect_id: 'brightness' }, 'BAD_ARGUMENT');
  await expectError('effect_list (無いクリップは NOT_FOUND)', 'effect_list', { clip_id: 999999 }, 'NOT_FOUND');
  await expectError('effect_remove (無い index は NOT_FOUND)', 'effect_remove', { clip_id: first?.clip_id, index: 99 }, 'NOT_FOUND');
  const fx2 = await histCount();
  await expectOk('effect_remove', 'effect_remove', { clip_id: first?.clip_id, index: fxIndex }, (d) => (d.removed === 'brightness' ? null : JSON.stringify(d)));
  record('effect_remove は履歴を増やす', (await histCount()) > fx2, `前=${fx2} 後=${await histCount()}`);

  // ---- フェード ----
  const fd0 = await histCount();
  await expectOk('fade (頭 0.5 秒)', 'fade', { clip_id: first?.clip_id, side: 'in', duration: 0.5 }, null);
  record('fade (新規) は履歴を増やす', (await histCount()) > fd0, `前=${fd0} 後=${await histCount()}`);
  const fd1 = await histCount();
  await expectOk('fade (長さを変える)', 'fade', { clip_id: first?.clip_id, side: 'in', duration: 0.8 }, null);
  record('fade (長さ変更) は履歴を増やす', (await histCount()) > fd1, `前=${fd1} 後=${await histCount()}`);
  const fd2 = await histCount();
  await expectOk('fade (長さ 0 で外す)', 'fade', { clip_id: first?.clip_id, side: 'in', duration: 0 }, null);
  record('fade (外す) は履歴を増やす', (await histCount()) > fd2, `前=${fd2} 後=${await histCount()}`);
  const fd3 = await histCount();
  await expectOk('fade (長さ 0 の状態から付け直す)', 'fade', { clip_id: first?.clip_id, side: 'in', duration: 0.4 }, null);
  record('fade (0 から変更) も undo 1 件を積む', (await histCount()) > fd3, `前=${fd3} 後=${await histCount()}`);
  await expectOk('fade (尻 0.3 秒)', 'fade', { clip_id: first?.clip_id, side: 'out', duration: 0.3 }, null);
  await expectError('fade (無いクリップは NOT_FOUND)', 'fade', { clip_id: 999999, side: 'in', duration: 1 }, 'NOT_FOUND');
  await expectError('fade (side 不正は拒否)', 'fade', { clip_id: first?.clip_id, side: 'mid', duration: 1 }, 'BAD_ARGUMENT');

  // ---- 音量 ----
  const stAudio = await stateOf();
  const audioClipOnTl = allClips(stAudio).find((c) => c.track_id === audioTrack?.track_id);
  const av0 = await histCount();
  await expectOk('audio_volume (クリップ -6 dB)', 'audio_volume', { clip_id: audioClipOnTl?.clip_id, db: -6 },
    (d) => (d.db === -6 ? null : JSON.stringify(d).slice(0, 300)));
  record('audio_volume は履歴を増やす', (await histCount()) > av0, `前=${av0} 後=${await histCount()}`);
  await expectOk('audio_volume (クリップを上書き -3 dB)', 'audio_volume', { clip_id: audioClipOnTl?.clip_id, db: -3 }, (d) => (d.db === -3 ? null : JSON.stringify(d)));
  await expectOk('audio_volume (トラック)', 'audio_volume', { track_id: audioTrack?.track_id, db: -2 }, (d) => (d.target === 'track' ? null : JSON.stringify(d)));
  await expectOk('audio_volume (マスター)', 'audio_volume', { master: true, db: -1 }, (d) => (d.target === 'master' ? null : JSON.stringify(d)));
  await expectError('audio_volume (範囲外は拒否)', 'audio_volume', { clip_id: audioClipOnTl?.clip_id, db: 200 }, 'BAD_ARGUMENT');
  await expectError('audio_volume (無いクリップは NOT_FOUND)', 'audio_volume', { clip_id: 999999, db: -3 }, 'NOT_FOUND');

  // ---- 字幕 ----
  await expectOk('subtitle_list (最初は空)', 'subtitle_list', {}, (d) => (d.count === 0 ? null : `count=${d.count}`));
  await expectOk('subtitle_style (Default を変える)', 'subtitle_style', { name: 'Default', size: 56, bold: true, color: '#ffffff' },
    (d) => (d.style?.size === 56 && d.style?.bold === true ? null : JSON.stringify(d).slice(0, 300)));
  const sub1 = await expectOk('subtitle_add', 'subtitle_add', { text: 'こんにちは', start: 1, duration: 2 },
    (d) => (d.subtitle?.subtitle_id >= 0 ? null : JSON.stringify(d).slice(0, 300)));
  await expectOk('subtitle_add (2 件目)', 'subtitle_add', { text: '二行目\nです', start: 4, duration: 2 }, null);
  await expectError('subtitle_add (同じ層で重なる時間は拒否)', 'subtitle_add', { text: 'x', start: 1.5, duration: 1 }, 'BAD_ARGUMENT');
  await expectOk('subtitle_list (2 件)', 'subtitle_list', {}, (d) => (d.count === 2 ? null : `count=${d.count}`));
  await expectOk('subtitle_edit (文字)', 'subtitle_edit', { subtitle_id: sub1.data.subtitle.subtitle_id, text: '書き換え後' },
    (d) => (d.subtitle?.text === '書き換え後' ? null : JSON.stringify(d).slice(0, 300)));
  await expectOk('subtitle_edit (長さ)', 'subtitle_edit', { subtitle_id: sub1.data.subtitle.subtitle_id, duration: 1.5 }, null);
  const srtPath = join(workDir, 'smoke.srt');
  writeFileSync(srtPath, '1\n00:00:10,000 --> 00:00:12,000\nインポート一\n\n2\n00:00:13,000 --> 00:00:15,000\nインポート二\n', 'utf8');
  await expectOk('subtitle_import', 'subtitle_import', { path: srtPath }, (d) => (d.imported === 2 ? null : JSON.stringify(d).slice(0, 300)));
  await expectOk('subtitle_list (インポート後 4 件)', 'subtitle_list', {}, (d) => (d.count === 4 ? null : `count=${d.count}`));
  await expectError('subtitle_import (無いファイルは拒否)', 'subtitle_import', { path: join(workDir, 'nothing.srt') }, 'NOT_FOUND');
  const sr0 = await histCount();
  await expectOk('subtitle_remove', 'subtitle_remove', { subtitle_id: sub1.data.subtitle.subtitle_id }, null);
  record('subtitle_remove は履歴を増やす', (await histCount()) > sr0, `前=${sr0} 後=${await histCount()}`);
  await expectOk('subtitle_list (消した後 3 件)', 'subtitle_list', {}, (d) => (d.count === 3 ? null : `count=${d.count}`));
  await expectOk('undo (字幕の削除を戻す)', 'undo', {}, null);
  await expectOk('subtitle_list (戻して 4 件)', 'subtitle_list', {}, (d) => (d.count === 4 && d.subtitles.some((s) => s.subtitle_id === sub1.data.subtitle.subtitle_id) ? null : `count=${d.count}`));
  await expectOk('redo (字幕の削除をやり直す)', 'redo', {}, null);
  await expectError('subtitle_remove (無い id は NOT_FOUND)', 'subtitle_remove', { subtitle_id: 999999 }, 'NOT_FOUND');
  await expectError('subtitle_edit (無い id は NOT_FOUND)', 'subtitle_edit', { subtitle_id: 999999, text: 'x' }, 'NOT_FOUND');

  // ---- タイトルと効果のツールが batch の中で使える ----
  const bt0 = await histCount();
  await expectOk('batch (タイトル + フェード + 字幕が undo 1 件)', 'batch', {
    title: 'タイトルと効果のまとめ',
    calls: [
      { tool: 'title_add', arguments: { text: 'まとめ', style: 'center_big', track_id: v2, position: 70, duration: 2 } },
      { tool: 'fade', arguments: { clip_id: first?.clip_id, side: 'out', duration: 0.2 } },
      { tool: 'subtitle_add', arguments: { text: 'まとめ字幕', start: 20, duration: 1 } },
    ],
  }, null);
  record('タイトルと効果のツールの batch は履歴を 1 件だけ増やす', (await histCount()) === bt0 + 1, `前=${bt0} 後=${await histCount()}`);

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
