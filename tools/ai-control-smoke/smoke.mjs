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
    images: (result.content ?? []).filter((c) => c.type === 'image'),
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
    // 確認と書き出し
    'frame_preview', 'contact_sheet', 'window_screenshot', 'monitor_seek', 'monitor_play', 'render_presets', 'render', 'render_wait',
    'render_abort', 'qc_check',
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

  // ================= 確認と書き出し: フレームの画像・コンタクトシート・画面・モニター・書き出し・検査 =================
  const pngBytes = (img) => Buffer.from(img?.data ?? '', 'base64');
  const isPng = (img) => img?.mimeType === 'image/png' && pngBytes(img).subarray(1, 4).toString('ascii') === 'PNG';
  const imagePaths = [];
  const histBefore4 = await histCount();

  // ---- frame_preview ----
  const fp1 = await expectOk('frame_preview (1 枚・PNG)', 'frame_preview', { position: 9.6 }, (d, r) => {
    if (r.images.length !== 1) return `画像が ${r.images.length} 枚`;
    if (!isPng(r.images[0])) return 'PNG ではない';
    const f = d.frames?.[0];
    if (!f || f.width > 960 || f.height > 960 || f.width < 100) return `大きさが想定と違う: ${JSON.stringify(f)}`;
    if (!f.path || !existsSync(f.path)) return '一時ファイル（path）が無い';
    return null;
  });
  record('frame_preview の画像は内容がある（真っ黒でも真っ白でもない圧縮サイズ）', pngBytes(fp1.images?.[0]).length > 6000, `${pngBytes(fp1.images?.[0]).length} バイト`);
  await expectOk('frame_preview (複数時刻 positions + frames)', 'frame_preview', { positions: [0.2, 1, '00:00:01.5'], frames: [90] }, (d, r) =>
    r.images.length === 4 && d.count === 4 ? null : `枚数 ${r.images.length}/${d.count}`);
  await expectOk('frame_preview (jpeg と max_size)', 'frame_preview', { position: 1, format: 'jpeg', quality: 70, max_size: 320 }, (d, r) =>
    r.images[0]?.mimeType === 'image/jpeg' && d.frames[0].width <= 320 && d.frames[0].height <= 320 ? null : `形式・大きさが想定と違う: ${r.images[0]?.mimeType} ${JSON.stringify(d.frames[0])}`);
  await expectError('frame_preview (時刻なしは拒否)', 'frame_preview', {}, 'BAD_ARGUMENT');
  await expectError('frame_preview (範囲外は拒否)', 'frame_preview', { position: 99999 }, 'BAD_ARGUMENT');
  await expectError('frame_preview (9 枚は拒否)', 'frame_preview', { frames: [0, 1, 2, 3, 4, 5, 6, 7, 8] }, 'BAD_ARGUMENT');
  await expectError('frame_preview (format 不正は拒否)', 'frame_preview', { position: 1, format: 'gif' }, 'BAD_ARGUMENT');

  // ---- モニターの位置は動かさない ----
  await expectOk('monitor_seek (5 秒へ)', 'monitor_seek', { position: 5 }, (d) => (d.requested_frame === 300 ? null : JSON.stringify(d)));
  await new Promise((r) => setTimeout(r, 400));
  const mon0 = await call('monitor_play', { play: false });
  await expectOk('frame_preview (モニターを動かさない)', 'frame_preview', { position: 20 }, null);
  const mon1 = await call('monitor_play', { play: false });
  record('frame_preview の前後でモニターの位置が変わらない', mon0.data.position_frame === mon1.data.position_frame && !mon1.isError,
    `前=${mon0.data.position_frame} 後=${mon1.data.position_frame}`);
  record('monitor_seek の位置が反映される', mon0.data.position_frame === 300, `position_frame=${mon0.data.position_frame}`);
  await expectError('monitor_seek (範囲外は拒否)', 'monitor_seek', { position: 99999 }, 'BAD_ARGUMENT');
  await expectError('monitor_seek (位置なしは拒否)', 'monitor_seek', {}, 'BAD_ARGUMENT');
  const play = await expectOk('monitor_play (再生を始める)', 'monitor_play', { play: true, position: 10 }, null);
  await new Promise((r) => setTimeout(r, 500));
  const playing = await call('monitor_play', { play: true });
  record('monitor_play で再生中になる', playing.data.playing === true && playing.data.position_frame > 600, `playing=${playing.data.playing} position_frame=${playing.data.position_frame}（開始時 ${play.data.position_frame}）`);
  const stopped = await call('monitor_play', { play: false });
  record('monitor_play (停止)', stopped.data.playing === false, `playing=${stopped.data.playing}`);

  // ---- contact_sheet ----
  const cs1 = await expectOk('contact_sheet (6 枚・3 列)', 'contact_sheet', { start: 0, end: 12, count: 6, columns: 3 }, (d, r) => {
    if (r.images.length !== 1 || !isPng(r.images[0])) return '画像が 1 枚の PNG でない';
    if (d.cells?.length !== 6 || d.rows !== 2 || d.columns !== 3) return `並びが想定と違う: ${JSON.stringify({ r: d.rows, c: d.columns, n: d.cells?.length })}`;
    if (d.width > 960 || d.height > 960) return `長辺が 960 を超えた: ${d.width}x${d.height}`;
    return null;
  });
  imagePaths.push(['contact_sheet 6 枚', cs1.data.path]);
  await expectOk('contact_sheet (48 枚でも長辺 960 以内)', 'contact_sheet', { count: 48, columns: 6 }, (d) =>
    d.width <= 960 && d.height <= 960 && d.cells?.length === 48 ? null : `${d.width}x${d.height} cells=${d.cells?.length}`);
  await expectError('contact_sheet (区間が逆は拒否)', 'contact_sheet', { start: 10, end: 5 }, 'BAD_ARGUMENT');
  await expectError('contact_sheet (長さを超える区間は拒否)', 'contact_sheet', { start: 0, end: 99999 }, 'BAD_ARGUMENT');

  // ---- window_screenshot ----
  const ws = await expectOk('window_screenshot', 'window_screenshot', {}, (d, r) => {
    if (r.images.length < 1 || !isPng(r.images[0])) return 'PNG の画像が無い';
    const s = d.screenshots?.[0];
    if (!s || s.width > 960 || s.height > 960) return `大きさが想定と違う: ${JSON.stringify(s)}`;
    return null;
  });
  imagePaths.push(['window_screenshot', ws.data.screenshots?.[0]?.path]);
  record('確認と書き出しの画像ツールは履歴を増やさない', (await histCount()) === histBefore4, `前=${histBefore4} 後=${await histCount()}`);

  // ---- タイトル・字幕の実描画（日本語）。映像のない区間（100 秒より後）に置き、黒地に文字だけを見る ----
  const titleText = 'マイクラ運動会';
  const titleCases = [
    { style: 'lower_third', at: 100, extra: { subtext: 'ブロック競走・開会式' } },
    { style: 'center_big', at: 106, extra: {} },
    { style: 'caption_band', at: 112, extra: {} },
  ];
  for (const c of titleCases) {
    const added = await expectOk(`title_add ${c.style} (${titleText})`, 'title_add', {
      text: titleText, style: c.style, track_id: v2, position: c.at, duration: 3, ...c.extra,
    }, (d) => (d.clip_id >= 0 ? null : 'clip_id が無い'));
    record(`title_add ${c.style} のフォントは Noto Sans JP`, added.data.font === 'Noto Sans JP', `font=${added.data.font}`);
    const shot = await expectOk(`frame_preview (タイトル ${c.style})`, 'frame_preview', { position: c.at + 1.5 }, (d, r) =>
      r.images.length === 1 && pngBytes(r.images[0]).length > 8000 ? null : `文字が描かれていない可能性: ${pngBytes(r.images[0]).length} バイト`);
    imagePaths.push([`タイトル ${c.style}`, shot.data.frames?.[0]?.path]);
  }
  // 字幕はタイムラインの終端（最後のクリップの終わり）より後ろは描かれないので、タイトル（center_big: 106〜109 秒）の中に置く
  await expectOk('subtitle_add (実描画の確認用)', 'subtitle_add', { text: 'マイクラ運動会の字幕です', start: 106.5, duration: 2.5 }, null);
  const subShot = await expectOk('frame_preview (字幕)', 'frame_preview', { position: 107.5 }, (d, r) =>
    r.images.length === 1 && pngBytes(r.images[0]).length > 8000 ? null : `字幕が描かれていない可能性: ${pngBytes(r.images[0]).length} バイト`);
  imagePaths.push(['字幕（center_big と同時）', subShot.data.frames?.[0]?.path]);

  console.log('\n--- 目で確かめる画像 ---');
  for (const [label, path] of imagePaths) console.log(`${label}: ${path}`);
  console.log('');

  // ---- render_presets ----
  const presets = await expectOk('render_presets (一覧)', 'render_presets', {}, (d) =>
    d.presets?.some((p) => p.name === 'MP4-H264/AAC') ? null : `MP4-H264/AAC が無い（${d.count} 件）`);
  await expectOk('render_presets (query)', 'render_presets', { query: 'h264' }, (d) => (d.count > 0 && d.presets.every((p) => /h264/i.test(p.name)) ? null : `count=${d.count}`));
  await expectOk('render_presets (name の詳細)', 'render_presets', { name: 'MP4-H264/AAC' }, (d) =>
    d.params?.includes('vcodec=libx264') && d.gpu_encoder_available === true ? null : JSON.stringify(d).slice(0, 300));
  await expectError('render_presets (無い名前は NOT_FOUND)', 'render_presets', { name: 'no-such-preset' }, 'NOT_FOUND');

  // ---- render の入力検査 ----
  const out = (name) => join(workDir, name).replaceAll('\\', '/');
  await expectError('render (output なしは拒否)', 'render', {}, 'BAD_ARGUMENT');
  await expectError('render (相対パスは拒否)', 'render', { output: 'relative.mp4' }, 'BAD_ARGUMENT');
  await expectError('render (無いプリセットは NOT_FOUND)', 'render', { output: out('x.mp4'), preset: 'no-such-preset' }, 'NOT_FOUND');
  await expectError('render (encoder 不正は拒否)', 'render', { output: out('x.mp4'), encoder: 'tpu' }, 'BAD_ARGUMENT');
  await expectError('render (範囲が逆は拒否)', 'render', { output: out('x.mp4'), in: 5, out: 2 }, 'BAD_ARGUMENT');
  await expectError('render (拡張子がプリセットと違うは拒否)', 'render', { output: out('x.avi') }, 'BAD_ARGUMENT');
  const existing = out('existing.mp4');
  writeFileSync(existing, 'このファイルは上書きされてはいけない', 'utf8');
  await expectError('render (既存のファイルは上書きしない)', 'render', { output: existing, in: 0, out: 1 }, 'FAILED');
  record('既存のファイルの中身が変わらない', readFileSync(existing, 'utf8') === 'このファイルは上書きされてはいけない');
  const nonH264 = (presets.data.presets ?? []).find((p) => p.vcodec && !['libx264', 'libx265', 'h264_amf', 'hevc_amf'].includes(p.vcodec) && p.extension);
  if (nonH264) {
    await expectError(`render (gpu は H.264/H.265 以外を拒否: ${nonH264.name})`, 'render', { output: out(`non.${nonH264.extension}`), preset: nonH264.name, encoder: 'gpu', in: 0, out: 1 }, 'FAILED');
  }

  // ---- render (CPU / x264) と qc_check ----
  const rangeIn = 0;
  const rangeOut = 3;
  const cpuOut = out('cpu.mp4');
  const cpuJob = await expectOk('render (cpu・0〜3 秒)', 'render', { output: cpuOut, in: rangeIn, out: rangeOut, encoder: 'cpu' }, (d) =>
    d.job_id && d.state === 'running' && d.vcodec === 'libx264' ? null : JSON.stringify(d).slice(0, 300));
  await expectError('render (実行中は 2 本目を拒否)', 'render', { output: out('second.mp4') }, 'FAILED');
  const cpuDone = await expectOk('render_wait (cpu)', 'render_wait', { job_id: cpuJob.data.job_id }, (d) =>
    d.state === 'finished' && d.exists && d.size_bytes > 10000 ? null : JSON.stringify(d).slice(0, 400));
  record('書き出したファイルがある（cpu）', existsSync(cpuOut), `${cpuDone.data.size_bytes} バイト・${cpuDone.data.elapsed_seconds} 秒`);
  const cpuQc = await expectOk('qc_check (cpu の出力)', 'qc_check', { job_id: cpuJob.data.job_id, expected_duration: rangeOut - rangeIn }, (d) => {
    if (d.file?.video?.codec !== 'h264') return `映像コーデックが h264 でない: ${JSON.stringify(d.file?.video)}`;
    if (d.file?.audio?.codec !== 'aac') return `音声コーデックが aac でない: ${JSON.stringify(d.file?.audio)}`;
    if (Math.abs(d.file.duration_seconds - 3) > 0.3) return `長さが 3 秒でない: ${d.file.duration_seconds}`;
    if (d.file.video.width !== 1920 || d.file.video.height !== 1080 || Math.round(d.file.video.fps) !== 60) return `解像度・fps が違う: ${JSON.stringify(d.file.video)}`;
    if (typeof d.loudness?.integrated_lufs !== 'number' || typeof d.loudness?.true_peak_dbtp !== 'number') return `ラウドネスが無い: ${JSON.stringify(d.loudness)}`;
    if (!Array.isArray(d.black) || !Array.isArray(d.freeze) || !Array.isArray(d.silence) || !Array.isArray(d.problems)) return '配列の項目が足りない';
    return null;
  });
  record('qc_check は書き出しの黒い区間（2〜3 秒）を見つける', (cpuQc.data.black ?? []).some((b) => b.start >= 1.5 && b.start <= 2.5 && b.end >= 2.5),
    JSON.stringify(cpuQc.data.black));
  record('cpu の出力には x264 の署名がある', cpuQc.data.file?.encoder_signature === 'x264', `encoder_signature=${cpuQc.data.file?.encoder_signature}`);
  console.log(`  (参考) cpu: ラウドネス=${JSON.stringify(cpuQc.data.loudness)} 問題=${JSON.stringify(cpuQc.data.problems)}`);
  const overwriteJob = await expectOk('render (cpu・overwrite: true で上書きできる)', 'render', { output: cpuOut, in: 0, out: 1, overwrite: true }, (d) => (d.job_id ? null : JSON.stringify(d)));
  await expectOk('render_wait (上書き)', 'render_wait', { job_id: overwriteJob.data.job_id }, (d) => (d.state === 'finished' ? null : JSON.stringify(d).slice(0, 300)));

  // ---- render (GPU / AMD の AMF) ----
  const gpuOut = out('gpu.mp4');
  const gpuJob = await expectOk('render (gpu・0〜3 秒)', 'render', { output: gpuOut, in: rangeIn, out: rangeOut, encoder: 'gpu' }, (d) =>
    d.job_id && d.vcodec === 'h264_amf' ? null : JSON.stringify(d).slice(0, 300));
  console.log(`  (参考) gpu のパラメーター: ${gpuJob.data.encoder_params}`);
  const gpuDone = await expectOk('render_wait (gpu)', 'render_wait', { job_id: gpuJob.data.job_id }, (d) =>
    d.state === 'finished' && d.exists && d.size_bytes > 10000 ? null : JSON.stringify(d).slice(0, 600));
  if (gpuDone.data.state === 'finished') {
    const gpuQc = await expectOk('qc_check (gpu の出力)', 'qc_check', { path: gpuOut, expected_duration: rangeOut - rangeIn }, (d) =>
      d.file?.video?.codec === 'h264' && Math.abs(d.file.duration_seconds - 3) < 0.3 ? null : JSON.stringify(d.file).slice(0, 300));
    record('gpu の出力には x264 の署名が無い（CPU に黙って落ちていない）', gpuQc.data.file?.encoder_signature === 'none', `encoder_signature=${gpuQc.data.file?.encoder_signature}`);
  }
  const hevcPreset = (presets.data.presets ?? []).find((p) => p.vcodec === 'libx265' && p.extension === 'mp4');
  if (hevcPreset) {
    const hevcJob = await expectOk(`render (gpu・H.265: ${hevcPreset.name})`, 'render', { output: out('gpu-hevc.mp4'), preset: hevcPreset.name, in: 0, out: 2, encoder: 'gpu' }, (d) =>
      d.vcodec === 'hevc_amf' ? null : JSON.stringify(d).slice(0, 300));
    const hevcDone = await expectOk('render_wait (gpu・H.265)', 'render_wait', { job_id: hevcJob.data.job_id }, (d) => (d.state === 'finished' ? null : JSON.stringify(d).slice(0, 600)));
    if (hevcDone.data.state === 'finished') {
      await expectOk('qc_check (gpu・H.265 の出力)', 'qc_check', { path: out('gpu-hevc.mp4') }, (d) =>
        d.file?.video?.codec === 'hevc' && d.file.encoder_signature !== 'x265' ? null : JSON.stringify(d.file).slice(0, 300));
    }
  }

  // ---- render の中止・待ちの途中経過・書き出し中の終了拒否 ----
  const longOut = out('long.mp4');
  const longJob = await expectOk('render (全体・中止の試験)', 'render', { output: longOut, encoder: 'cpu' }, (d) => (d.job_id ? null : JSON.stringify(d)));
  const waitShort = await expectOk('render_wait (timeout 1 秒は途中経過を返す)', 'render_wait', { job_id: longJob.data.job_id, timeout: 1 }, (d) =>
    d.state === 'running' && typeof d.progress === 'number' ? null : `state=${d.state}（全体の書き出しが 1 秒以内に終わった）`);
  await expectError('app_quit (書き出し中は拒否)', 'app_quit', {}, 'FAILED');
  await expectOk('render_abort', 'render_abort', { job_id: longJob.data.job_id }, null);
  await expectError('render_wait (中止した書き出し)', 'render_wait', { job_id: longJob.data.job_id }, 'FAILED');
  const aborted = await call('render_wait', { job_id: longJob.data.job_id });
  record('中止した書き出しの state は aborted', aborted.data.state === 'aborted', `state=${aborted.data.state}`);
  await expectError('render_wait (無い job_id は NOT_FOUND)', 'render_wait', { job_id: 'render-9999' }, 'NOT_FOUND');
  await expectError('render_abort (無い job_id は NOT_FOUND)', 'render_abort', { job_id: 'render-9999' }, 'NOT_FOUND');

  // ---- qc_check の入力検査 ----
  await expectError('qc_check (path なしは拒否)', 'qc_check', {}, 'BAD_ARGUMENT');
  await expectError('qc_check (無いファイルは NOT_FOUND)', 'qc_check', { path: out('nothing.mp4') }, 'NOT_FOUND');
  await expectError('qc_check (動画でないファイルは FAILED)', 'qc_check', { path: srtPath }, 'FAILED');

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

  if (!keep) rmSync(workDir, { recursive: true, force: true });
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
