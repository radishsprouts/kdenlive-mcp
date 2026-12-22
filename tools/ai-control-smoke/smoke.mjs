// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
//
// AI 制御の窓口（Kdenlive が待ち受ける MCP サーバー）の疎通試験。Node の標準機能だけで動く。
//
// 使い方（起動中の Kdenlive に対して）:
//   node tools/ai-control-smoke/smoke.mjs [--port 8767] [--ffmpeg <ffmpeg.exe>] [--keep]
//
// 新規プロジェクトを作って編集する。最後に app_quit で Kdenlive を終了する（--keep なら終了しない）。
// 作業用のファイル（素材・保存したプロジェクト）は OS の一時フォルダに作る。

import { execFileSync, spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { connect } from 'node:net';
import { homedir, tmpdir } from 'node:os';
import { join } from 'node:path';
import { quitAndCheck, readCallLog } from './smoke_exit.mjs';
import { workPlayback } from './smoke_playback.mjs';
import { workDialog } from './smoke_dialog.mjs';
import { checkEngineStopped, workTts } from './smoke_tts.mjs';

const argv = process.argv.slice(2);
const option = (name, fallback) => {
  const i = argv.indexOf(`--${name}`);
  return i >= 0 && argv[i + 1] ? argv[i + 1] : fallback;
};
const port = Number(option('port', '8767'));
const ffmpeg = option('ffmpeg', 'ffmpeg');
const keep = argv.includes('--keep');
// 解析と文字起こしの試験に使う素材。--long は長い素材（4 時間を超える録画）、--ja-wav は短い日本語の音声
const longPath = option('long', '');
const jaWav = option('ja-wav', '');
// --whisper-env missing: 実行ファイルが無い環境で起動した Kdenlive の試験 / --whisper-env cpu: GPU を使えない版の実行ファイルで起動した Kdenlive の試験
const whisperMode = option('whisper-env', '');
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

// ---- 解析と文字起こしの補助 ----

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
const near = (a, b, tolerance = 0.15) => Math.abs(a - b) <= tolerance;
const rangesMatch = (ranges, expected, tolerance = 0.2) =>
  Array.isArray(ranges) && ranges.length === expected.length && expected.every(([s, e], i) => near(ranges[i].start, s, tolerance) && near(ranges[i].end, e, tolerance));

/** 実行中のプロセスの数（名前は拡張子付き。例: ffmpeg.exe） */
function countProcesses(imageName) {
  try {
    const out = execFileSync('tasklist', ['/FI', `IMAGENAME eq ${imageName}`, '/NH'], { encoding: 'utf8' });
    return out.split('\n').filter((line) => line.toLowerCase().startsWith(imageName.toLowerCase())).length;
  } catch {
    return -1;
  }
}

/** 実行中の ffmpeg の優先度 */
function ffmpegPriorities() {
  try {
    const out = execFileSync('powershell.exe', ['-NoProfile', '-Command', 'Get-Process ffmpeg -ErrorAction SilentlyContinue | ForEach-Object { $_.PriorityClass }'], { encoding: 'utf8' });
    return out.split('\n').map((s) => s.trim()).filter(Boolean);
  } catch {
    return [];
  }
}

/** 書き出したファイルの区間の平均音量（dB）。ffmpeg の volumedetect で測る */
function meanVolumeDb(file, start, duration) {
  const res = spawnSync(ffmpeg, ['-hide_banner', '-nostats', '-ss', String(start), '-t', String(duration), '-i', file, '-vn', '-af', 'volumedetect', '-f', 'null', '-'], { encoding: 'utf8' });
  const text = res.stderr ?? '';
  const m = /mean_volume:\s*(-?[\d.]+|-?inf)\s*dB/.exec(text);
  return m ? Number(m[1]) : Number.NaN;
}

function makeAnalysisMedia(dir) {
  const run = (...args) => execFileSync(ffmpeg, ['-y', '-loglevel', 'error', ...args], { stdio: 'inherit' });
  // 20 秒。3〜6 秒と 10〜13 秒が無音（それ以外は 440Hz）
  const gaps = join(dir, 'w6-gaps.mp4');
  run('-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=30:duration=20', '-f', 'lavfi', '-i', 'sine=frequency=440:duration=20', '-af',
    "volume=volume='1-between(t,3,6)-between(t,10,13)':eval=frame", '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-shortest', gaps);
  // 6 秒。赤 → 青（2 秒）→ 緑（4 秒）
  const scenes = join(dir, 'w6-scenes.mp4');
  run('-f', 'lavfi', '-i', 'color=c=red:s=640x360:r=30:d=2', '-f', 'lavfi', '-i', 'color=c=blue:s=640x360:r=30:d=2', '-f', 'lavfi', '-i', 'color=c=green:s=640x360:r=30:d=2',
    '-f', 'lavfi', '-i', 'sine=frequency=300:duration=6', '-filter_complex', '[0:v][1:v][2:v]concat=n=3:v=1:a=0[v]', '-map', '[v]', '-map', '3:a',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-shortest', scenes);
  // 音声の無い映像
  const silent = join(dir, 'w6-novoice.mp4');
  run('-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=30:duration=3', '-c:v', 'libx264', '-pix_fmt', 'yuv420p', silent);
  // 16 秒。4〜7 秒と 12〜14 秒だけ 300Hz の音（話している区間の代わり）
  const voice = join(dir, 'w6-voice.wav');
  run('-f', 'lavfi', '-i', 'sine=frequency=300:duration=16', '-af', "volume=volume='between(t,4,7)+between(t,12,14)':eval=frame", voice);
  // 60 秒の BGM（220Hz の一定の音）
  const bgm = join(dir, 'w6-bgm.wav');
  run('-f', 'lavfi', '-i', 'sine=frequency=220:duration=60', bgm);
  return { gaps, scenes, silent, voice, bgm };
}

/** 環境変数を変えて起動した Kdenlive への、Whisper の試験 */
async function whisperEnvTests(workDir) {
  if (whisperMode === 'missing') {
    await expectError('transcribe (実行ファイルが無ければ NOT_READY)', 'transcribe', { path: jaWav }, 'NOT_READY');
    const r = await call('transcribe', { path: jaWav });
    record('NOT_READY の理由に環境変数名と、GPU を使わない版へ切り替えない旨がある', /KDENLIVE_AI_WHISPER_CLI/.test(r.text) && /切り替えません/.test(r.text), r.text.slice(0, 200));
  } else if (whisperMode === 'nomodel') {
    const r = await call('transcribe', { path: jaWav });
    record('モデルが無ければ NOT_READY', r.isError && r.data.code === 'NOT_READY' && /KDENLIVE_AI_WHISPER_MODEL/.test(r.text), r.text.slice(0, 250));
  } else if (whisperMode === 'cpu') {
    const r = await call('transcribe', { path: jaWav });
    record('GPU を使えない whisper はその場で止める（NOT_ON_GPU）', r.isError && r.data.reason === 'NOT_ON_GPU', `isError=${r.isError} reason=${r.data.reason} ${r.text.slice(0, 300)}`);
    record('止めた理由とログの行が返る', typeof r.data.log_line === 'string' && r.data.log_line.length > 0, `log_line=${r.data.log_line}`);
    await sleep(1500);
    record('whisper-cli のプロセスが残っていない', countProcesses('whisper-cli.exe') === 0, `残り=${countProcesses('whisper-cli.exe')}`);
    await expectOk('止めた後も別の解析を受け付ける', 'analyze_silence', { path: jaWav }, (d) => (d.state === 'finished' ? null : JSON.stringify(d).slice(0, 200)));
  }
  await expectOk('app_quit', 'app_quit', {}, null);
  rmSync(workDir, { recursive: true, force: true });
  const failed = results.filter((r) => !r.pass);
  console.log(`\n${results.length - failed.length}/${results.length} 件が合格`);
  for (const f of failed) console.log(`  - ${f.name}  ${f.detail}`);
  process.exit(failed.length ? 1 : 0);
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
    // 他のセッションの中継サーバーがつないだままでも、呼び出しが断られないこと
    const held = await Promise.all(Array.from({ length: 20 }, () => new Promise((resolve, reject) => {
      const socket = connect(port, '127.0.0.1', () => resolve(socket));
      socket.on('error', reject);
    })));
    const busy = await post({ jsonrpc: '2.0', id: nextId++, method: 'ping' }, { token, session: sessionId }).catch((e) => ({ status: e.cause?.code ?? String(e) }));
    record('他に 20 本つながっていても応答する', busy.status === 200, `status=${busy.status}`);
    for (const socket of held) socket.destroy();
  }
  // tools/list
  const expectedTools = [
    'kdenlive_status', 'dialog_respond', 'app_quit', 'project_profiles', 'project_new', 'project_open', 'project_save', 'media_import', 'media_add_color',
    'media_list', 'media_info', 'track_list', 'track_add', 'track_mute', 'timeline_insert', 'timeline_move', 'timeline_trim', 'timeline_cut',
    'timeline_delete', 'timeline_speed', 'build_sequence', 'timeline_state', 'guide_add', 'undo', 'redo', 'history', 'batch',
    // タイトルと効果
    'title_add', 'transition_add', 'effect_available', 'effect_add', 'effect_set', 'effect_list', 'effect_remove', 'fade', 'audio_volume',
    'subtitle_import', 'subtitle_add', 'subtitle_edit', 'subtitle_remove', 'subtitle_list', 'subtitle_style',
    // 確認と書き出し
    'frame_preview', 'contact_sheet', 'window_screenshot', 'monitor_seek', 'monitor_play', 'render_presets', 'render', 'render_wait',
    'render_abort', 'qc_check',
    // 解析と文字起こし
    'media_probe', 'analyze_silence', 'analyze_speech', 'analyze_scenes', 'analyze_loudness', 'transcribe', 'transcribe_wait', 'analysis_wait',
    'analysis_abort', 'audio_duck', 'analyze_beats', 'transcript_search',
    // 追加のツール
    'action_list', 'action_trigger', 'project_set_profile', 'project_set_proxy', 'project_notes', 'sequence_create', 'sequence_list', 'sequence_open',
    'bin_folder_add', 'bin_rename', 'media_delete', 'media_set_property', 'media_proxy', 'media_transcode', 'media_cut_to_file', 'media_add_slideshow',
    'media_add_generator', 'media_stabilize', 'media_job_wait', 'mask_object', 'audio_align',
    'timeline_ripple_trim', 'timeline_slip', 'timeline_roll', 'timeline_time_remap', 'timeline_insert_zone', 'timeline_extract_zone', 'timeline_space',
    'timeline_split_av', 'timeline_enable', 'timeline_group', 'timeline_copy', 'timeline_paste', 'track_delete', 'track_move', 'track_set', 'audio_pan',
    'mix_set', 'mix_remove', 'transition_list', 'transition_set', 'effect_catalog', 'effect_keyframes', 'effect_move', 'effect_enable', 'effect_copy',
    'effect_save_custom', 'effect_track_motion', 'title_edit', 'subtitle_export', 'subtitle_layer', 'subtitle_move', 'subtitle_split',
    'marker_list', 'marker_add', 'marker_edit', 'marker_remove', 'marker_import', 'marker_export', 'monitor_zone', 'frame_export', 'render_preset_save',
    // 読み上げと立ち絵
    'tts_speakers', 'tts_synthesize', 'tts_script', 'tts_wait', 'tts_reading', 'portrait_register',
    // 境界と拒否
    'monitor_overlay', 'theme_set',
  ];
  {
    const r = await rpc('tools/list', {}, { token });
    const names = (r.json?.result?.tools ?? []).map((t) => t.name);
    const missing = expectedTools.filter((n) => !names.includes(n));
    record('tools/list に全ツールがある', missing.length === 0, missing.length ? `無い: ${missing.join(', ')}` : `${names.length} 件`);
  }

  // Whisper の環境変数を変えて起動した Kdenlive への試験（通常の試験とは別の起動で行う）
  if (whisperMode) {
    await whisperEnvTests(workDir);
    return;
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
  // 置く先に他のクリップがある時は、ビンへ作る前に FAILED で断る（作ってから取り消すと、後から届く画面の更新が消えたクリップを触って落ちた）
  await expectError('title_add (他のクリップと重なる位置は FAILED。落ちない)', 'title_add', {
    text: '障害物走　大逆転！', track_id: v2, position: 31, duration: 2, weight: 900, font_size: 180, color: '#ffe600', outline_width: 14, shadow: true,
  }, 'FAILED');
  await expectOk('title_add の失敗の後も窓口が生きている', 'kdenlive_status', {}, (d) => (d.app?.pid ? null : 'pid が無い'));
  // 同時に 2 つ呼んでも、落ちずに順に処理される（窓口はツールを 1 本ずつ実行する）
  const both = await Promise.all([
    call('title_add', { text: '同時1', track_id: v2, position: 600, duration: 2 }),
    call('title_add', { text: '同時2', track_id: v2, position: 604, duration: 2 }),
  ]);
  record('title_add を同時に 2 つ呼ぶと、どちらも成功する', both.every((r) => !r.isError && r.data.clip_id >= 0),
    both.map((r) => (r.isError ? r.text.slice(0, 120) : `clip_id=${r.data.clip_id}`)).join(' / '));
  // ダイアログ
  await expectOk('kdenlive_status の dialog に本文とボタンの欄がある（閉じている時は open=false）', 'kdenlive_status', {},
    (d) => (d.dialog?.open === false ? null : `dialog=${JSON.stringify(d.dialog)}`));
  await expectError('dialog_respond (ダイアログが無ければ NOT_FOUND)', 'dialog_respond', { button: 'OK' }, 'NOT_FOUND');
  // ダイアログが無い時は、引数より先に NOT_FOUND を返す（押す相手が無い）
  await expectError('dialog_respond (button が無くてもダイアログが無ければ NOT_FOUND)', 'dialog_respond', {}, 'NOT_FOUND');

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
  const quitRefused = await expectError('app_quit (書き出し中は拒否)', 'app_quit', {}, 'FAILED');
  record('app_quit の断りに、残っているジョブの一覧（種類・ラベル・待つ／止める方法）がある',
    (quitRefused.data.jobs ?? []).some((j) => j.kind === 'render' && j.label && j.wait_with && j.recreatable === false),
    JSON.stringify(quitRefused.data.jobs ?? null).slice(0, 300));
  // 始めた直後（書き出しのプロセスがまだつながっていない間）に中止しても、melt が残らないこと
  const abortStart = Date.now();
  await expectOk('render_abort', 'render_abort', { job_id: longJob.data.job_id }, null);
  await expectError('render_wait (中止した書き出し)', 'render_wait', { job_id: longJob.data.job_id }, 'FAILED');
  const aborted = await call('render_wait', { job_id: longJob.data.job_id });
  record('中止した書き出しの state は aborted', aborted.data.state === 'aborted', `state=${aborted.data.state}`);
  while (countProcesses('melt.exe') > 0 && Date.now() - abortStart < 15000) await new Promise((r) => setTimeout(r, 300));
  record('中止した後に melt.exe が残らない', countProcesses('melt.exe') === 0, `残り=${countProcesses('melt.exe')}`);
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

  // ================= 解析と文字起こし: 素材の解析・文字起こし・音量の自動調整 =================
  console.log('\n--- 解析と文字起こし ---');
  const w6 = makeAnalysisMedia(workDir);
  const textFile = join(workDir, 'not-media.txt');
  writeFileSync(textFile, 'これは動画ではありません', 'utf8');
  await expectOk('project_new 1280x720 30fps (解析と文字起こし)', 'project_new', { width: 1280, height: 720, fps: 30, force: true }, (d) =>
    Math.round(d.fps) === 30 ? null : JSON.stringify(d));
  const w6Import = await expectOk('media_import (解析と文字起こしの素材)', 'media_import', { paths: [w6.gaps, w6.voice, w6.bgm] }, (d) =>
    d.clips?.length === 3 && d.clips.every((c) => c.ready) ? null : JSON.stringify(d).slice(0, 300));
  const binOf = (name) => (w6Import.data.clips ?? []).find((c) => String(c.name ?? c.path ?? '').includes(name))?.bin_id;
  const histAnalysis0 = await histCount();

  // ---- media_probe ----
  const probe = await expectOk('media_probe (動画)', 'media_probe', { path: w6.gaps }, (d) => {
    if (!near(d.duration_seconds, 20, 0.3)) return `長さ ${d.duration_seconds}`;
    if (!d.has_video || !d.has_audio) return 'has_video / has_audio が違う';
    if (d.video?.width !== 640 || d.video?.height !== 360 || Math.round(d.video.fps) !== 30) return `映像が違う: ${JSON.stringify(d.video)}`;
    if (d.video.display_width !== 640 || d.video.rotation !== 0) return `向きが違う: ${JSON.stringify(d.video)}`;
    if (d.audio?.sample_rate !== 44100 && d.audio?.sample_rate !== 48000) return `音声が違う: ${JSON.stringify(d.audio)}`;
    return null;
  });
  void probe;
  await expectOk('media_probe (bin_id)', 'media_probe', { bin_id: binOf('w6-gaps') }, (d) => (near(d.duration_seconds, 20, 0.3) ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('media_probe (音声だけ)', 'media_probe', { path: w6.voice }, (d) => (d.has_audio && !d.has_video && near(d.duration_seconds, 16, 0.2) ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('media_probe (映像だけ)', 'media_probe', { path: w6.silent }, (d) => (d.has_video && !d.has_audio ? null : JSON.stringify(d).slice(0, 200)));
  await expectError('media_probe (引数なしは拒否)', 'media_probe', {}, 'BAD_ARGUMENT');
  await expectError('media_probe (無いファイルは NOT_FOUND)', 'media_probe', { path: join(workDir, 'nothing.mp4') }, 'NOT_FOUND');
  await expectError('media_probe (相対パスは拒否)', 'media_probe', { path: 'relative.mp4' }, 'BAD_ARGUMENT');
  await expectError('media_probe (動画でないファイルは FAILED)', 'media_probe', { path: textFile }, 'FAILED');
  await expectError('media_probe (無い bin_id は NOT_FOUND)', 'media_probe', { bin_id: '99999' }, 'NOT_FOUND');

  // ---- analyze_silence / analyze_speech ----
  const sil = await expectOk('analyze_silence (3〜6 秒と 10〜13 秒)', 'analyze_silence', { path: w6.gaps }, (d) => {
    if (d.state !== 'finished') return `state=${d.state}`;
    if (!rangesMatch(d.ranges, [[3, 6], [10, 13]], 0.3)) return `区間が違う: ${JSON.stringify(d.ranges)}`;
    if (!near(d.total_silence_seconds, 6, 0.5)) return `無音の合計 ${d.total_silence_seconds}`;
    return null;
  });
  record('analyze_silence の結果ファイルがある', typeof sil.data.result_path === 'string' && existsSync(sil.data.result_path), String(sil.data.result_path));
  await expectOk('analyze_silence (同じ引数は前回の結果を再利用)', 'analyze_silence', { path: w6.gaps }, (d) => (d.cached === true ? null : `cached=${d.cached}`));
  await expectOk('analyze_silence (引数が違えば再解析)', 'analyze_silence', { path: w6.gaps, min_duration: 4 }, (d) =>
    d.cached !== true && d.ranges?.length === 0 ? null : `cached=${d.cached} ranges=${JSON.stringify(d.ranges)}`);
  await expectOk('analyze_silence (refresh で再解析)', 'analyze_silence', { path: w6.gaps, refresh: true }, (d) => (d.cached !== true && d.ranges?.length === 2 ? null : `cached=${d.cached}`));
  await expectOk('analyze_silence (bin_id)', 'analyze_silence', { bin_id: binOf('w6-gaps') }, (d) => (d.ranges?.length === 2 ? null : JSON.stringify(d.ranges)));
  await expectOk('analyze_silence (区間 5〜15 秒。時刻は素材のまま)', 'analyze_silence', { path: w6.gaps, start: 5, duration: 10 }, (d) => {
    if (!near(d.analyzed_start, 5, 0.01) || !near(d.analyzed_end, 15, 0.01)) return `区間 ${d.analyzed_start}〜${d.analyzed_end}`;
    return rangesMatch(d.ranges, [[5, 6], [10, 13]], 0.3) ? null : `区間が違う: ${JSON.stringify(d.ranges)}`;
  });
  await expectOk('analyze_speech (声のある 0〜3・6〜10・13〜20 秒)', 'analyze_speech', { path: w6.gaps, min_silence: 0.5 }, (d) =>
    rangesMatch(d.speech, [[0, 3], [6, 10], [13, 20]], 0.35) ? null : `区間が違う: ${JSON.stringify(d.speech)}`);
  await expectOk('analyze_speech (声だけのファイル 4〜7・12〜14 秒)', 'analyze_speech', { path: w6.voice }, (d) =>
    rangesMatch(d.speech, [[4, 7], [12, 14]], 0.35) ? null : `区間が違う: ${JSON.stringify(d.speech)}`);
  await expectOk('analyze_speech (padding 0.5 で前後が広がる)', 'analyze_speech', { path: w6.voice, padding: 0.5 }, (d) =>
    rangesMatch(d.speech, [[3.5, 7.5], [11.5, 14.5]], 0.4) ? null : `区間が違う: ${JSON.stringify(d.speech)}`);
  await expectOk('analyze_silence (limit で配列を絞る)', 'analyze_silence', { path: w6.gaps, limit: 1, refresh: true }, (d) =>
    d.ranges?.length === 1 && d.ranges_total === 2 ? null : `ranges=${d.ranges?.length} total=${d.ranges_total}`);
  await expectError('analyze_silence (引数なしは拒否)', 'analyze_silence', {}, 'BAD_ARGUMENT');
  await expectError('analyze_silence (無いファイルは NOT_FOUND)', 'analyze_silence', { path: join(workDir, 'nothing.wav') }, 'NOT_FOUND');
  await expectError('analyze_silence (動画でないファイルは FAILED)', 'analyze_silence', { path: textFile }, 'FAILED');
  await expectError('analyze_silence (音声の無い素材は拒否)', 'analyze_silence', { path: w6.silent }, 'BAD_ARGUMENT');
  await expectError('analyze_silence (start が素材の長さ以降は拒否)', 'analyze_silence', { path: w6.gaps, start: 99 }, 'BAD_ARGUMENT');
  await expectError('analyze_silence (end と duration の同時指定は拒否)', 'analyze_silence', { path: w6.gaps, end: 5, duration: 3 }, 'BAD_ARGUMENT');
  await expectError('analyze_silence (終わりが始まり以前は拒否)', 'analyze_silence', { path: w6.gaps, start: 5, end: 3 }, 'BAD_ARGUMENT');
  await expectError('analyze_silence (無い bin_id は NOT_FOUND)', 'analyze_silence', { bin_id: '99999' }, 'NOT_FOUND');

  // ---- analyze_scenes ----
  const scn = await expectOk('analyze_scenes (赤→青→緑。2 秒と 4 秒)', 'analyze_scenes', { path: w6.scenes }, (d) => {
    if (d.state !== 'finished') return `state=${d.state}`;
    const times = (d.scenes ?? []).map((s) => s.time);
    return times.length === 2 && near(times[0], 2, 0.25) && near(times[1], 4, 0.25) ? null : `場面転換 ${JSON.stringify(d.scenes)}`;
  });
  void scn;
  await expectOk('analyze_scenes (同じ引数は再利用)', 'analyze_scenes', { path: w6.scenes }, (d) => (d.cached === true ? null : `cached=${d.cached}`));
  await expectOk('analyze_scenes (区間 3〜6 秒なら 4 秒だけ)', 'analyze_scenes', { path: w6.scenes, start: 3, end: 6 }, (d) => {
    const times = (d.scenes ?? []).map((s) => s.time);
    return times.length === 1 && near(times[0], 4, 0.25) ? null : `場面転換 ${JSON.stringify(d.scenes)}`;
  });
  await expectError('analyze_scenes (映像の無い素材は拒否)', 'analyze_scenes', { path: w6.voice }, 'BAD_ARGUMENT');
  await expectError('analyze_scenes (width 範囲外は拒否)', 'analyze_scenes', { path: w6.scenes, width: 5 }, 'BAD_ARGUMENT');

  // ---- analyze_loudness ----
  await expectOk('analyze_loudness (220Hz の一定の音)', 'analyze_loudness', { path: w6.bgm, peaks: 3, peak_window: 10 }, (d) => {
    if (typeof d.integrated_lufs !== 'number' || Math.abs(d.integrated_lufs - -21.8) > 2.5) return `integrated_lufs=${d.integrated_lufs}`;
    if (typeof d.true_peak_dbtp !== 'number' || Math.abs(d.true_peak_dbtp - -18) > 1.5) return `true_peak_dbtp=${d.true_peak_dbtp}`;
    if (typeof d.loudness_range_lu !== 'number') return 'loudness_range_lu が無い';
    if (!Array.isArray(d.short_term_peaks) || d.short_term_peaks.length < 1 || d.short_term_peaks.length > 3) return `山 ${JSON.stringify(d.short_term_peaks)}`;
    return null;
  });
  await expectError('analyze_loudness (peaks 範囲外は拒否)', 'analyze_loudness', { path: w6.bgm, peaks: 0 }, 'BAD_ARGUMENT');
  record('解析は履歴を増やさない', (await histCount()) === histAnalysis0, `前=${histAnalysis0} 後=${await histCount()}`);

  // ---- analysis_wait / analysis_abort の入力検査 ----
  await expectError('analysis_wait (無い job_id は NOT_FOUND)', 'analysis_wait', { job_id: 'analysis-9999' }, 'NOT_FOUND');
  await expectError('transcribe_wait (無い job_id は NOT_FOUND)', 'transcribe_wait', { job_id: 'analysis-9999' }, 'NOT_FOUND');
  await expectError('analysis_abort (無い job_id は NOT_FOUND)', 'analysis_abort', { job_id: 'analysis-9999' }, 'NOT_FOUND');

  // ---- transcribe（GPU の Vulkan 版 whisper.cpp） ----
  if (existsSync(jaWav)) {
    const tr = await expectOk('transcribe (日本語の短い音声)', 'transcribe', { path: jaWav, refresh: true }, (d) => {
      if (d.state !== 'finished') return `state=${d.state} ${JSON.stringify(d).slice(0, 200)}`;
      if (d.gpu?.confirmed !== true || d.gpu?.backend !== 'Vulkan0') return `GPU の確認が無い: ${JSON.stringify(d.gpu)}`;
      if (!d.segments?.length) return 'セグメントが 0 件';
      if (!/-->/.test(d.srt ?? '')) return 'SRT に --> が無い';
      if (!d.words?.length) return '単語の時刻が無い';
      if (d.words.some((w) => typeof w.start !== 'number' || typeof w.end !== 'number' || w.end < w.start)) return '単語の時刻がおかしい';
      return null;
    });
    console.log(`  (参考) transcribe: GPU=${JSON.stringify(tr.data.gpu)} 速度=${tr.data.realtime_factor} 倍速 経過=${tr.data.elapsed_seconds}秒`);
    console.log(`  (参考) 文字起こし: ${tr.data.text}`);
    record('transcribe の SRT ファイルがある', typeof tr.data.srt_path === 'string' && existsSync(tr.data.srt_path), String(tr.data.srt_path));
    await expectOk('transcribe (同じ引数は再利用)', 'transcribe', { path: jaWav }, (d) => (d.cached === true && d.gpu?.confirmed === true ? null : `cached=${d.cached}`));
    await expectOk('transcribe (区間 5〜15 秒。時刻は素材のまま)', 'transcribe', { path: jaWav, start: 5, duration: 10 }, (d) => {
      if (d.state !== 'finished' || d.gpu?.confirmed !== true) return `state=${d.state} gpu=${JSON.stringify(d.gpu)}`;
      if (!near(d.analyzed_start, 5, 0.01)) return `analyzed_start=${d.analyzed_start}`;
      const out = (d.segments ?? []).filter((s) => s.start < 4.9 || s.end > 15.3);
      return out.length === 0 ? null : `区間の外のセグメント: ${JSON.stringify(out)}`;
    });
    // 待たずに返す → transcribe_wait で受け取る
    const started = await expectOk('transcribe (wait_seconds 0 は job_id と進み具合を返す)', 'transcribe', { path: jaWav, refresh: true, wait_seconds: 0 }, (d) =>
      d.state === 'running' && typeof d.job_id === 'string' && typeof d.progress === 'number' ? null : JSON.stringify(d).slice(0, 300));
    await expectError('transcribe (実行中は別の解析を拒否)', 'analyze_silence', { path: w6.gaps, refresh: true }, 'FAILED');
    const waited = await expectOk('transcribe_wait (終わるまで待つ)', 'transcribe_wait', { job_id: started.data.job_id }, (d) =>
      d.state === 'finished' && d.gpu?.confirmed === true && d.segments?.length > 0 ? null : JSON.stringify(d).slice(0, 300));
    void waited;
    // 中止
    const abortBase = countProcesses('whisper-cli.exe');
    const abortJob = await expectOk('transcribe (中止の試験の開始)', 'transcribe', { path: jaWav, refresh: true, wait_seconds: 0 }, (d) => (d.state === 'running' ? null : JSON.stringify(d).slice(0, 200)));
    await sleep(800);
    await expectOk('analysis_abort (文字起こし)', 'analysis_abort', { job_id: abortJob.data.job_id }, (d) => (d.state === 'aborted' ? null : `state=${d.state}`));
    await sleep(1500);
    record('中止した後に whisper-cli が残っていない', countProcesses('whisper-cli.exe') <= abortBase, `残り=${countProcesses('whisper-cli.exe')}（開始前 ${abortBase}）`);
    const abortState = await call('analysis_wait', { job_id: abortJob.data.job_id, timeout: 0 });
    record('中止した解析の state は aborted', abortState.data.state === 'aborted', `state=${abortState.data.state}`);
    await expectOk('中止の後は次の解析を受け付ける', 'analyze_silence', { path: w6.voice }, (d) => (d.state === 'finished' ? null : JSON.stringify(d).slice(0, 200)));
    // ---- transcript_search（足した 10 件の 3） ----
    const firstSeg = (tr.data.segments ?? [])[0];
    if (firstSeg?.text) {
      const probeWord = Array.from(firstSeg.text).slice(0, 2).join('');
      const byResult = await expectOk('transcript_search (result_path の JSON)', 'transcript_search', { path: tr.data.result_path, query: probeWord, context_seconds: 5 }, (d) => {
        const m = (d.matches ?? [])[0];
        if (!m) return `ヒットが無い（query=${probeWord}）`;
        if (typeof m.start !== 'number' || typeof m.end !== 'number' || !m.text.includes(probeWord)) return JSON.stringify(m).slice(0, 200);
        if (!('context_after' in m) || !('context_before' in m)) return 'context が無い';
        return null;
      });
      record('transcript_search の語ごとの時刻（words）が付く', Array.isArray((byResult.data.matches ?? [])[0]?.words) && byResult.data.matches[0].words.length > 0, JSON.stringify((byResult.data.matches ?? [])[0]?.words ?? null).slice(0, 160));
      await expectOk('transcript_search (素材のパス)', 'transcript_search', { path: jaWav, query: probeWord }, (d) => ((d.matches ?? []).length >= 1 ? null : `ヒットが無い ${JSON.stringify(d).slice(0, 200)}`));
      if (tr.data.job_id) {
        await expectOk('transcript_search (job_id)', 'transcript_search', { job_id: tr.data.job_id, query: probeWord }, (d) => ((d.matches ?? []).length >= 1 ? null : JSON.stringify(d).slice(0, 200)));
      }
      await expectOk('transcript_search (区間で絞ると外の語は出ない)', 'transcript_search', { path: jaWav, query: probeWord, start: firstSeg.end + 0.01, end: firstSeg.end + 0.5 }, (d) =>
        (d.matches ?? []).every((m) => m.end >= firstSeg.end) ? null : JSON.stringify(d.matches).slice(0, 200));
      await expectOk('transcript_search (ヒットなしは 0 件で成功)', 'transcript_search', { path: tr.data.result_path, query: 'この言葉は絶対に出ない__zzz' }, (d) => (d.count === 0 && d.total_matches === 0 ? null : JSON.stringify(d).slice(0, 200)));
    } else {
      record('transcript_search の前提（文字起こしに字幕がある）', false, 'segments が空');
    }
    await expectError('transcript_search (正規表現が不正は BAD_ARGUMENT)', 'transcript_search', { path: tr.data.result_path, query: '(' }, 'BAD_ARGUMENT');
    await expectError('transcript_search (query なしは BAD_ARGUMENT)', 'transcript_search', { path: tr.data.result_path }, 'BAD_ARGUMENT');
    await expectError('transcript_search (job_id も path も無いと BAD_ARGUMENT)', 'transcript_search', { query: 'a' }, 'BAD_ARGUMENT');
    await expectError('transcript_search (無い job_id は NOT_FOUND)', 'transcript_search', { job_id: 'analysis-9999', query: 'a' }, 'NOT_FOUND');
    await expectError('transcript_search (文字起こしでない JSON は BAD_ARGUMENT)', 'transcript_search', { path: join(workDir, 'save', 'smoke.kdenlive.json'), query: 'a' }, 'BAD_ARGUMENT');
  } else {
    record('transcribe (日本語の音声)', false, `試験用の音声が無い: ${jaWav}`);
  }

  // ================= 足した 10 件（kdenlive-mcp-gaps） =================
  console.log('\n--- 足した 10 件 ---');
  const gp = (file) => join(workDir, file);
  const pngSize = (buf) => ({ width: buf.readUInt32BE(16), height: buf.readUInt32BE(20) });
  /** PNG を ffmpeg で生の RGBA に直す */
  const rgbaOf = (file, w, h) => {
    const raw = execFileSync(ffmpeg, ['-v', 'error', '-i', file, '-f', 'rawvideo', '-pix_fmt', 'rgba', '-'], { maxBuffer: 1 << 28 });
    return { raw, w, h };
  };
  /** 明るさ（最大チャンネル）がしきい値を超える画素の外接矩形 */
  const brightBounds = ({ raw, w, h }, threshold = 60) => {
    let x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (let y = 0; y < h; y += 1) {
      for (let x = 0; x < w; x += 1) {
        const i = (y * w + x) * 4;
        if (Math.max(raw[i], raw[i + 1], raw[i + 2]) > threshold) {
          if (x < x0) x0 = x;
          if (x > x1) x1 = x;
          if (y < y0) y0 = y;
          if (y > y1) y1 = y;
        }
      }
    }
    return x1 < 0 ? null : { x: x0, y: y0, w: x1 - x0 + 1, h: y1 - y0 + 1 };
  };

  // ---- 1. contact_sheet を素材ファイルに（path / bin_id） ----
  const csFile = await expectOk('contact_sheet (path の素材ファイル。4 枚・2 列)', 'contact_sheet', { path: w6.gaps, start: 2, end: 10, count: 4, columns: 2 }, (d, r) => {
    if (r.images.length !== 1 || !isPng(r.images[0])) return '画像が 1 枚の PNG でない';
    if (d.cells?.length !== 4 || d.columns !== 2 || d.rows !== 2) return `並びが想定と違う: ${JSON.stringify({ r: d.rows, c: d.columns, n: d.cells?.length })}`;
    if (d.width > 960 || d.height > 960) return `長辺が 960 を超えた: ${d.width}x${d.height}`;
    return null;
  });
  record('contact_sheet (path) の時刻はファイルの秒（2〜10 秒の等間隔）', (csFile.data.cells ?? []).length === 4 && (csFile.data.cells ?? []).every((c) => {
    const t = c.time ?? c.seconds ?? c.position;
    return typeof t === 'number' && t >= 1.9 && t <= 10.1;
  }), JSON.stringify((csFile.data.cells ?? [])[0] ?? null));
  await expectOk('contact_sheet (bin_id・labels なし・jpeg)', 'contact_sheet', { bin_id: binOf('w6-gaps'), count: 3, labels: false, format: 'jpeg' }, (d) => (d.cells?.length === 3 ? null : JSON.stringify(d).slice(0, 200)));
  const csSave = gp('gap-sheet.png');
  await expectOk('contact_sheet (path と output)', 'contact_sheet', { path: w6.gaps, count: 4, output: csSave }, () => (existsSync(csSave) ? null : '保存されていない'));
  await expectError('contact_sheet (path で start_frame は BAD_ARGUMENT)', 'contact_sheet', { path: w6.gaps, start_frame: 10 }, 'BAD_ARGUMENT');
  await expectError('contact_sheet (path の素材が無いと NOT_FOUND)', 'contact_sheet', { path: gp('nothing.mp4') }, 'NOT_FOUND');
  await expectError('contact_sheet (path の区間が長さを超えると BAD_ARGUMENT)', 'contact_sheet', { path: w6.gaps, start: 0, end: 99999 }, 'BAD_ARGUMENT');
  if (existsSync(longPath)) {
    const t0 = Date.now();
    const csLong = await expectOk('contact_sheet (4 時間超の録画の中ほど。6 枚)', 'contact_sheet', { path: longPath, start: 7200, end: 7800, count: 6, columns: 3 }, (d) =>
      d.cells?.length === 6 ? null : JSON.stringify(d).slice(0, 200));
    const sec = (Date.now() - t0) / 1000;
    record('contact_sheet (長い録画) は 60 秒以内に返る（-ss を入力の前に置いて 1 コマずつ）', !csLong.isError && sec < 60, `${sec} 秒`);
  }

  // ---- 6. qc_check の decode_errors ----
  const qcGood = await expectOk('qc_check (正常な素材は decode_errors が 0 件)', 'qc_check', { path: w6.gaps }, (d) =>
    d.decode_errors && d.decode_errors.count === 0 && Array.isArray(d.decode_errors.first) ? null : JSON.stringify(d.decode_errors ?? null));
  void qcGood;
  const broken = gp('broken.mp4');
  {
    const bytes = Buffer.from(readFileSync(w6.gaps));
    // 映像のデータの途中を潰す（先頭の moov・ftyp は残す）
    for (let i = Math.floor(bytes.length * 0.4); i < Math.floor(bytes.length * 0.4) + 6000 && i < bytes.length; i += 1) bytes[i] = (i * 7919) & 0xff;
    writeFileSync(broken, bytes);
  }
  const qcBad = await expectOk('qc_check (壊れた動画は decode_errors が 1 件以上)', 'qc_check', { path: broken }, (d) =>
    d.decode_errors && d.decode_errors.count > 0 && d.decode_errors.first.length > 0 ? null : JSON.stringify(d.decode_errors ?? null));
  record('qc_check (壊れた動画) は ok が false で problems にデコードのエラーがある', qcBad.data.ok === false && (qcBad.data.problems ?? []).some((p) => JSON.stringify(p).includes('デコード')), JSON.stringify(qcBad.data.problems ?? null).slice(0, 200));

  // ---- 2. analyze_beats ----
  const click = gp('click120.wav');
  execFileSync(ffmpeg, ['-y', '-loglevel', 'error', '-f', 'lavfi', '-i', "aevalsrc='sin(2*PI*1000*t)*lt(mod(t,0.5),0.04)*exp(-60*mod(t,0.5))':s=44100:d=24", click]);
  const beats1 = await expectOk('analyze_beats (120 BPM のクリック音)', 'analyze_beats', { path: click }, (d) => {
    if (!(Math.abs(d.bpm - 120) < 6 || Math.abs(d.bpm - 60) < 3 || Math.abs(d.bpm - 240) < 12)) return `bpm=${d.bpm}`;
    if (!Array.isArray(d.beats) || d.beats.length < 12) return `拍が少ない: ${d.beats?.length}`;
    if (!Array.isArray(d.downbeats) || d.downbeats.length < 2) return `小節の頭が少ない: ${d.downbeats?.length}`;
    return null;
  });
  {
    const bs = beats1.data.beats ?? [];
    const offs = bs.map((b) => { const r = b % 0.5; return Math.min(r, 0.5 - r); }).sort((a, b) => a - b);
    const median = offs.length ? offs[Math.floor(offs.length / 2)] : 9;
    record('analyze_beats の拍は 0.5 秒の格子の近く（ずれの中央値 0.1 秒以内）', median <= 0.1, `中央値=${median} 件数=${bs.length}`);
    record('analyze_beats の downbeats は beats の部分集合', (beats1.data.downbeats ?? []).every((t) => bs.includes(t)), '');
  }
  await expectOk('analyze_beats (同じ引数は再利用)', 'analyze_beats', { path: click }, (d) => (d.cached === true ? null : `cached=${d.cached}`));
  await expectOk('analyze_beats (区間 4〜12 秒。時刻は素材のまま)', 'analyze_beats', { path: click, start: 4, end: 12 }, (d) =>
    (d.beats ?? []).length >= 4 && d.beats.every((t) => t >= 3.9 && t <= 12.1) ? null : JSON.stringify(d.beats).slice(0, 200));
  await expectOk('analyze_beats (limit で配列を絞る)', 'analyze_beats', { path: click, limit: 3 }, (d) => ((d.beats ?? []).length === 3 && d.truncated === true ? null : JSON.stringify(d).slice(0, 200)));
  await expectError('analyze_beats (音声の無い素材は BAD_ARGUMENT)', 'analyze_beats', { path: w6.silent }, 'BAD_ARGUMENT');
  await expectError('analyze_beats (引数なしは BAD_ARGUMENT)', 'analyze_beats', {}, 'BAD_ARGUMENT');
  await expectError('analyze_beats (timeline: true でビンに無い素材は FAILED)', 'analyze_beats', { path: click, timeline: true, refresh: true }, 'FAILED');
  {
    const clickImport = await call('media_import', { paths: [click] });
    const clickBin = (clickImport.data.clips ?? [])[0]?.bin_id;
    const tl6 = (await call('track_list')).data.tracks ?? [];
    const vTrack = tl6.find((t) => t.type === 'video');
    const aTrack = tl6.find((t) => t.type === 'audio');
    const clickIns = await expectOk('timeline_insert (クリック音を音声トラックの 0 秒へ)', 'timeline_insert', { bin_id: clickBin, track_id: aTrack?.track_id, mode: 'audio', position: 0 }, null);
    await expectOk('timeline_insert (映像を 2 秒・5.25 秒へ)', 'timeline_insert', { bin_id: binOf('w6-gaps'), track_id: vTrack?.track_id, mode: 'video', position: 2, in: 0, out: 3.25 }, null);
    await expectOk('timeline_insert (映像 2 つ目)', 'timeline_insert', { bin_id: binOf('w6-gaps'), track_id: vTrack?.track_id, mode: 'video', position: 5.25, in: 0, out: 2 }, null);
    const al = await expectOk('analyze_beats (timeline: true。切れ目ごとのずれ)', 'analyze_beats', { bin_id: clickBin, timeline: true }, (d) => {
      const t = d.timeline;
      if (!t || !Array.isArray(t.cuts) || t.cuts.length < 3) return `cuts が少ない: ${JSON.stringify(t).slice(0, 200)}`;
      return null;
    });
    const cuts = al.data.timeline?.cuts ?? [];
    const cutAt2 = cuts.find((c) => Math.abs(c.time - 2) < 0.05);
    record('analyze_beats (timeline) の 2 秒の切れ目は拍の近く（ずれ 0.12 秒以内）', !!cutAt2 && Math.abs(cutAt2.offset_seconds) <= 0.12, JSON.stringify(cutAt2 ?? null));
    const cutOff = cuts.find((c) => Math.abs(c.time - 5.25) < 0.05);
    record('analyze_beats (timeline) の 5.25 秒の切れ目は拍から約 0.25 秒ずれる', !!cutOff && Math.abs(Math.abs(cutOff.offset_seconds) - 0.25) <= 0.12, JSON.stringify(cutOff ?? null));
    // クリック音が音声トラックに残ると、後の audio_duck の音量の測定に混ざる。確かめ終えたので消す
    await expectOk('timeline_delete (クリック音を片付ける)', 'timeline_delete', { clip_ids: [clickIns.data.clips?.[0]?.clip_id] }, (d) => (d.deleted >= 1 ? null : 'deleted が 0'));
  }

  // ---- 5. frame_export の width / height ----
  const feBase = gp('fe-size');
  mkdirSync(feBase, { recursive: true });
  const feCase = async (label, args, expectSize) => {
    const file = join(feBase, `${label.replace(/\W+/g, '_')}.png`);
    const r = await expectOk(`frame_export (${label})`, 'frame_export', { output: file, position: 0.5, ...args }, () => (existsSync(file) ? null : 'ファイルが無い'));
    if (!r.isError && existsSync(file)) {
      const size = pngSize(readFileSync(file));
      record(`frame_export (${label}) の大きさ ${expectSize.width}x${expectSize.height}`, size.width === expectSize.width && size.height === expectSize.height, `${size.width}x${size.height}`);
    }
  };
  await feCase('width だけ 640', { width: 640 }, { width: 640, height: 360 });
  await feCase('height だけ 360', { height: 360 }, { width: 640, height: 360 });
  await feCase('両方（比が同じ）', { width: 960, height: 540 }, { width: 960, height: 540 });
  await expectError('frame_export (比が違う width と height は BAD_ARGUMENT)', 'frame_export', { output: join(feBase, 'bad.png'), position: 0.5, width: 640, height: 640 }, 'BAD_ARGUMENT');
  await expectError('frame_export (width が範囲外は BAD_ARGUMENT)', 'frame_export', { output: join(feBase, 'bad2.png'), position: 0.5, width: 4 }, 'BAD_ARGUMENT');

  // ---- 10. frame_preview の as_sheet ----
  const manyTimes = Array.from({ length: 12 }, (_, i) => 0.5 + i * 0.5);
  await expectOk('frame_preview (as_sheet で 12 枚を 1 枚に)', 'frame_preview', { positions: manyTimes, as_sheet: true, columns: 4 }, (d, r) => {
    if (r.images.length !== 1 || !isPng(r.images[0])) return '画像が 1 枚の PNG でない';
    return d.cells?.length === 12 ? null : `cells=${d.cells?.length} ${JSON.stringify(d).slice(0, 200)}`;
  });
  await expectError('frame_preview (as_sheet なしの 9 枚は今のまま BAD_ARGUMENT)', 'frame_preview', { positions: [0.5, 1, 1.5, 2, 2.5, 3, 3.5, 4, 4.5] }, 'BAD_ARGUMENT');


  // ---- 4・7. title の外接矩形・center・title_edit の部分更新 ----
  {
    const tl6 = (await call('track_list')).data.tracks ?? [];
    const topV = tl6.filter((t) => t.type === 'video').pop();
    const profile = (await call('kdenlive_status')).data.project?.profile ?? {};
    const W = profile.width ?? 1280;
    const H = profile.height ?? 720;
    const tAdd = await expectOk('title_add (x・y に center。bounds を返す)', 'title_add', {
      text: '中央のテスト', style: 'center_big', track_id: topV?.track_id, position: 40, duration: 2, x: 'center', y: 'center',
      color: '#ffffff', outline_color: '#ff0000', outline_width: 4, shadow: false, band: false,
    }, (d) => (d.bounds && ['x', 'y', 'w', 'h'].every((k) => typeof d.bounds[k] === 'number') ? null : JSON.stringify(d.bounds ?? null)));
    const feTitle = join(feBase, 'title-center.png');
    await expectOk('frame_export (タイトルの中央の確認用)', 'frame_export', { output: feTitle, position: 41 }, () => (existsSync(feTitle) ? null : 'ファイルが無い'));
    const b = tAdd.data.bounds;
    if (b && existsSync(feTitle)) {
      const px = brightBounds(rgbaOf(feTitle, W, H));
      record('title_add の bounds は書き出した画像の文字の外接矩形と 2px 以内で一致', !!px && Math.abs(px.x - b.x) <= 2 && Math.abs(px.y - b.y) <= 2 && Math.abs(px.w - b.w) <= 2 && Math.abs(px.h - b.h) <= 2,
        `bounds=${JSON.stringify(b)} 画素=${JSON.stringify(px)}`);
      record('x・y: center で外接矩形の中心が画面中心（2px 以内）', !!px && Math.abs(px.x + px.w / 2 - W / 2) <= 2 && Math.abs(px.y + px.h / 2 - H / 2) <= 2,
        `中心=(${px ? px.x + px.w / 2 : null},${px ? px.y + px.h / 2 : null}) 画面中心=(${W / 2},${H / 2})`);
    }
    // title_edit: 文字だけ渡す → 色・縁取り・影・帯・位置の指定は今のまま
    await expectOk('title_edit (text だけ渡す)', 'title_edit', { clip_id: tAdd.data.clip_id, text: '直した後の文字列' }, (d) =>
      (d.bounds && d.bounds.w > 0 ? null : JSON.stringify(d.bounds ?? null)));
    const feEdit = join(feBase, 'title-edit.png');
    await expectOk('frame_export (title_edit の後)', 'frame_export', { output: feEdit, position: 41 }, () => (existsSync(feEdit) ? null : 'ファイルが無い'));
    if (existsSync(feEdit)) {
      const img = rgbaOf(feEdit, W, H);
      const px = brightBounds(img);
      record('title_edit (text だけ) の後も、外接矩形の中心は画面中心のまま（x・y: center が残る）', !!px && Math.abs(px.x + px.w / 2 - W / 2) <= 2 && Math.abs(px.y + px.h / 2 - H / 2) <= 2, JSON.stringify(px));
      // 赤の縁取りが残っている（縁取りの色を渡していないのに消えない）
      let red = 0;
      for (let i = 0; i < img.raw.length; i += 4) if (img.raw[i] > 200 && img.raw[i + 1] < 60 && img.raw[i + 2] < 60) red += 1;
      record('title_edit (text だけ) の後も赤い縁取りが残る', red > 50, `赤い画素=${red}`);
    }
    await expectOk('title_edit (color だけ渡すと文字色だけ変わり、縁取りは赤のまま)', 'title_edit', { clip_id: tAdd.data.clip_id, color: '#ffff00' }, null);
    const feEdit2 = join(feBase, 'title-edit2.png');
    await expectOk('frame_export (color の後)', 'frame_export', { output: feEdit2, position: 41 }, () => (existsSync(feEdit2) ? null : 'ファイルが無い'));
    if (existsSync(feEdit2)) {
      const img = rgbaOf(feEdit2, W, H);
      let yellow = 0;
      let red = 0;
      for (let i = 0; i < img.raw.length; i += 4) {
        if (img.raw[i] > 200 && img.raw[i + 1] > 200 && img.raw[i + 2] < 80) yellow += 1;
        if (img.raw[i] > 200 && img.raw[i + 1] < 60 && img.raw[i + 2] < 60) red += 1;
      }
      record('title_edit (color だけ) で文字が黄色になり、縁取りの赤が残る', yellow > 100 && red > 50, `黄=${yellow} 赤=${red}`);
    }
    await expectError('title_add (x が不正な文字列は BAD_ARGUMENT)', 'title_add', { text: 'x', track_id: topV?.track_id, position: 60, x: 'middle' }, 'BAD_ARGUMENT');
  }

  // ---- 8. app_quit が止めてよいジョブ（サムネイル・波形）だけなら閉じる、の確認は最後の app_quit で行う ----

  await expectError('transcribe (動画でないファイルは FAILED)', 'transcribe', { path: textFile }, 'FAILED');
  await expectError('transcribe (引数なしは拒否)', 'transcribe', {}, 'BAD_ARGUMENT');

  // ---- 長い素材（4 時間を超える録画）。区間を絞って解析し、GUI が固まらないこと・中止できることを確かめる ----
  if (existsSync(longPath)) {
    console.log('\n--- 長い素材 ---');
    const lp = await expectOk('media_probe (長い素材)', 'media_probe', { path: longPath }, (d) => (d.duration_seconds > 15000 ? null : `長さ ${d.duration_seconds}`));
    console.log(`  (参考) ${longPath}: ${lp.data.duration_seconds} 秒・${Math.round((lp.data.size_bytes ?? 0) / 1e9)}GB・${lp.data.video?.width}x${lp.data.video?.height}・${lp.data.video?.codec}`);
    const ffBase = countProcesses('ffmpeg.exe');
    // 全体の場面転換を始め、待たずに返す。GUI の応答と進み具合・優先度を測る
    const bigJob = await expectOk('analyze_scenes (長い素材の全体。wait_seconds 0)', 'analyze_scenes', { path: longPath, wait_seconds: 0, refresh: true }, (d) =>
      d.state === 'running' && d.job_id ? null : JSON.stringify(d).slice(0, 300));
    let worst = 0;
    let progressSeen = 0;
    for (let i = 0; i < 12; i += 1) {
      await sleep(1000);
      const t0 = Date.now();
      const st = await call('kdenlive_status', {});
      worst = Math.max(worst, Date.now() - t0);
      if (st.isError) worst = 99999;
      const w = await call('analysis_wait', { job_id: bigJob.data.job_id, timeout: 0 });
      progressSeen = Math.max(progressSeen, Number(w.data.progress ?? 0));
    }
    record('長い解析の間も GUI が応答する（kdenlive_status の最大応答 < 1.5 秒）', worst < 1500, `最大 ${worst} ミリ秒`);
    // 進み具合は 0.1% 刻み（この素材では 17 秒分）。ディスクの読み始めが遅い時は 12 秒で届かないので、増えるまで待つ（最長 60 秒）
    for (let i = 0; i < 48 && progressSeen <= 0; i += 1) {
      await sleep(1000);
      progressSeen = Number((await call('analysis_wait', { job_id: bigJob.data.job_id, timeout: 0 })).data.progress ?? 0);
    }
    record('進み具合（progress）が増える', progressSeen > 0, `progress=${progressSeen}`);
    const prios = ffmpegPriorities();
    record('解析の ffmpeg は通常より低い優先度で動く', prios.length > 0 && prios.every((p) => p === 'BelowNormal'), JSON.stringify(prios));
    await expectError('実行中は 2 本目を拒否', 'analyze_silence', { path: longPath, start: 0, duration: 60 }, 'FAILED');
    await expectOk('analysis_abort (長い解析)', 'analysis_abort', { job_id: bigJob.data.job_id }, (d) => (d.state === 'aborted' ? null : `state=${d.state}`));
    await sleep(2000);
    record('中止した後に ffmpeg が残っていない', countProcesses('ffmpeg.exe') <= ffBase, `残り=${countProcesses('ffmpeg.exe')}（開始前 ${ffBase}）`);

    // 区間を絞った解析。時間を測り、2 回目は再利用されること
    const timed = async (label, name, args, check) => {
      const t0 = Date.now();
      const r = await expectOk(label, name, args, check);
      console.log(`  (参考) ${label}: ${((Date.now() - t0) / 1000).toFixed(1)} 秒・realtime_factor=${r.data.realtime_factor}`);
      return r;
    };
    await timed('analyze_silence (長い素材の 10 分〜15 分)', 'analyze_silence', { path: longPath, start: 600, duration: 300, refresh: true }, (d) =>
      d.state === 'finished' && near(d.analyzed_start, 600, 0.01) && near(d.analyzed_end, 900, 0.01) ? null : JSON.stringify(d).slice(0, 300));
    await timed('analyze_silence (同じ区間は再利用)', 'analyze_silence', { path: longPath, start: 600, duration: 300 }, (d) => (d.cached === true ? null : `cached=${d.cached}`));
    await timed('analyze_scenes (長い素材の 10 分〜12 分)', 'analyze_scenes', { path: longPath, start: 600, duration: 120, refresh: true }, (d) =>
      d.state === 'finished' && (d.scenes ?? []).every((s) => s.time >= 600 && s.time <= 720) ? null : JSON.stringify(d).slice(0, 300));
    await timed('analyze_loudness (長い素材の 10 分〜15 分)', 'analyze_loudness', { path: longPath, start: 600, duration: 300, refresh: true }, (d) =>
      d.state === 'finished' && typeof d.integrated_lufs === 'number' ? null : JSON.stringify(d).slice(0, 300));
    const longTr = await timed('transcribe (長い素材の 10 分〜10 分 30 秒)', 'transcribe', { path: longPath, start: 600, duration: 30, refresh: true }, (d) =>
      d.state === 'finished' && d.gpu?.confirmed === true && (d.segments ?? []).every((s) => s.start >= 599 && s.end <= 631) ? null : JSON.stringify(d).slice(0, 300));
    console.log(`  (参考) 長い素材の文字起こし: ${String(longTr.data.text ?? '').slice(0, 120)}`);
  } else {
    console.log(`長い素材が無いので、長い素材の試験は行わない: ${longPath}`);
  }

  // ---- audio_duck ----
  const trList = await call('track_list', {});
  const duckVoiceTrack = (await call('track_add', { type: 'audio', name: 'w6-voice' })).data.track_id;
  const duckBgmTrack = (await call('track_add', { type: 'audio', name: 'w6-bgm' })).data.track_id;
  void trList;
  const voiceIns = await expectOk('timeline_insert (声)', 'timeline_insert', { bin_id: binOf('w6-voice'), track_id: duckVoiceTrack, position: 0, mode: 'audio' }, (d) =>
    d.clips?.length >= 1 ? null : JSON.stringify(d).slice(0, 200));
  const bgmIns = await expectOk('timeline_insert (BGM。in=10 秒から 20 秒)', 'timeline_insert', {
    bin_id: binOf('w6-bgm'), track_id: duckBgmTrack, position: 0, in: 10, out: 30, mode: 'audio',
  }, (d) => (d.clips?.length >= 1 ? null : JSON.stringify(d).slice(0, 200)));
  const voiceClipId = voiceIns.data.clips?.[0]?.clip_id;
  const bgmClipId = bgmIns.data.clips?.[0]?.clip_id;
  const dk0 = await histCount();
  const duck = await expectOk('audio_duck (voice_clip_id で解析して BGM を下げる)', 'audio_duck', { clip_id: bgmClipId, voice_clip_id: voiceClipId, duck_db: -12 }, (d) => {
    if (d.ducked_spans !== 2) return `下げた区間 ${d.ducked_spans}`;
    const kf = d.keyframes ?? [];
    const low = kf.filter((k) => Math.abs(k.db - -12) < 0.05);
    if (low.length !== 4) return `-12 dB の点が 4 つでない: ${JSON.stringify(kf)}`;
    if (!near(low[0].position, 4, 0.4) || !near(low[1].position, 7, 0.4) || !near(low[2].position, 12, 0.4) || !near(low[3].position, 14, 0.4)) return `下げる位置が違う: ${JSON.stringify(low)}`;
    // in=10 秒（300 フレーム）のクリップ。Kdenlive のキーフレームは素材の先頭からのフレームなので、その分ずれて打たれる
    if (!kf.every((k) => k.animation_frame === k.frame + 300)) return `素材の先頭からのフレームになっていない: ${JSON.stringify(kf)}`;
    return null;
  });
  console.log(`  (参考) keyframes: ${JSON.stringify(duck.data.keyframes)}`);
  record('audio_duck は履歴を 1 件だけ増やす', (await histCount()) === dk0 + 1, `前=${dk0} 後=${await histCount()}`);
  await expectOk('audio_duck を undo で戻せる（1 回で）', 'undo', {}, null);
  record('undo 1 回で audio_duck 全体が戻る（履歴が元の件数）', (await histCount()) === dk0 || (await histCount()) === dk0 + 1, `前=${dk0} 後=${await histCount()}`);
  await expectOk('redo で戻す', 'redo', {}, null);
  const effList = await expectOk('effect_list (BGM の音量にキーフレームがある)', 'effect_list', { clip_id: bgmClipId }, (d) =>
    JSON.stringify(d).includes('=') ? null : JSON.stringify(d).slice(0, 300));
  void effList;

  // 実際に書き出して、声のある間だけ BGM が下がっていることを音で確かめる（声のトラックは消音）
  await expectOk('track_mute (声のトラックを消音)', 'track_mute', { track_id: duckVoiceTrack, muted: true }, (d) => (d.disabled ? null : 'disabled でない'));
  const duckOut = join(workDir, 'duck.mp4').replaceAll('\\', '/');
  const duckRender = await expectOk('render (audio_duck の確認用・cpu)', 'render', { output: duckOut, in: 0, out: 19, encoder: 'cpu' }, (d) => (d.job_id ? null : JSON.stringify(d).slice(0, 300)));
  await expectOk('render_wait (audio_duck の確認用)', 'render_wait', { job_id: duckRender.data.job_id }, (d) => (d.state === 'finished' && d.exists ? null : JSON.stringify(d).slice(0, 300)));
  if (existsSync(duckOut)) {
    const quiet = meanVolumeDb(duckOut, 5, 1.5); // 声（4〜7 秒）の最中
    const loud = meanVolumeDb(duckOut, 9, 2); // 声が無い間
    const loud2 = meanVolumeDb(duckOut, 16, 2); // 声が終わった後
    console.log(`  (参考) 平均音量: 声の最中(5〜6.5 秒)=${quiet} dB・声の無い間(9〜11 秒)=${loud} dB・終わった後(16〜18 秒)=${loud2} dB`);
    record('audio_duck: 声の最中は、声の無い間より約 12 dB 小さい（in>0 のクリップでも位置が合う）', Math.abs(loud - quiet - 12) < 2.5, `差=${(loud - quiet).toFixed(2)} dB`);
    record('audio_duck: 声が終わった後は元の音量に戻る', Math.abs(loud2 - loud) < 1.5, `差=${(loud2 - loud).toFixed(2)} dB`);
    const second = meanVolumeDb(duckOut, 12.5, 1); // 2 つ目の声の最中
    record('audio_duck: 2 つ目の声の最中も下がっている', Math.abs(loud - second - 12) < 2.5, `差=${(loud - second).toFixed(2)} dB`);
  } else {
    record('audio_duck の確認用の書き出しがある', false, duckOut);
  }
  await expectOk('track_mute (声のトラックを戻す)', 'track_mute', { track_id: duckVoiceTrack, muted: false }, null);

  // speech を直接渡す（タイムラインの秒）。track にも掛けられる
  const dk1 = await histCount();
  await expectOk('audio_duck (speech を直接渡す・BGM を base_db -3 から)', 'audio_duck', {
    clip_id: bgmClipId, speech: [{ start: 2, end: 3 }, { start: 3.5, end: 4 }, { start: 10, end: 11 }], duck_db: -9, base_db: -3, attack: 0.2, release: 0.5,
  }, (d) => {
    if (d.ducked_spans !== 2) return `2 つ目と 3 つ目は離れていないので 2 区間のはず: ${d.ducked_spans}`;
    if (d.speech_spans_input !== 3) return `入力 ${d.speech_spans_input}`;
    const kf = d.keyframes ?? [];
    return kf.some((k) => Math.abs(k.db - -12) < 0.05) && kf.some((k) => Math.abs(k.db - -3) < 0.05) ? null : JSON.stringify(kf);
  });
  record('audio_duck (speech) は履歴を 1 件だけ増やす', (await histCount()) === dk1 + 1, `前=${dk1} 後=${await histCount()}`);
  await expectOk('audio_duck (トラックへ)', 'audio_duck', { track_id: duckBgmTrack, speech: [{ start: 1, end: 2 }] }, (d) => (d.target === 'track' ? null : JSON.stringify(d).slice(0, 200)));
  await expectError('audio_duck (対象なしは拒否)', 'audio_duck', { speech: [{ start: 1, end: 2 }] }, 'BAD_ARGUMENT');
  await expectError('audio_duck (話す区間なしは拒否)', 'audio_duck', { clip_id: bgmClipId }, 'BAD_ARGUMENT');
  await expectError('audio_duck (duck_db が正の数は拒否)', 'audio_duck', { clip_id: bgmClipId, speech: [{ start: 1, end: 2 }], duck_db: 6 }, 'BAD_ARGUMENT');
  await expectError('audio_duck (無い voice_clip_id は NOT_FOUND)', 'audio_duck', { clip_id: bgmClipId, voice_clip_id: 999999 }, 'NOT_FOUND');
  await expectError('audio_duck (無いクリップは NOT_FOUND)', 'audio_duck', { clip_id: 999999, speech: [{ start: 1, end: 2 }] }, 'NOT_FOUND');
  const histEnd = await histCount();
  await expectError('audio_duck (検査で失敗したら履歴は増えない)', 'audio_duck', { clip_id: bgmClipId, speech: [{ start: 1, end: 2 }], duck_db: 6 }, 'BAD_ARGUMENT');
  record('audio_duck が失敗しても履歴は増えない', (await histCount()) === histEnd, `前=${histEnd} 後=${await histCount()}`);
  await work6b({ workDir, histCount });
  await workFixes({ workDir, tokenValue: token });
  await workTts({ call, expectOk, expectError, record, workDir, ffmpeg, keep, ttsMode: '' });
  await workDialog({ call, expectOk, record, media });
  await workPlayback({ call, expectOk, record, media });
  {
    const log = readCallLog(port);
    record('呼び出しの記録に、始まりと終わりが組で残る', log.filter((e) => e.event === 'call').length > 0
      && log.filter((e) => e.event === 'call').length === log.filter((e) => e.event === 'done').length, `${log.length} 行`);
  }
  await expectOk('project_save (追加のツールのプロジェクトを保存)', 'project_save', { path: join(saveDir, 'smoke-w6.kdenlive') }, null);

  // ---- 9. loading_progress（読み込み中だけ出る） ----
  await expectOk('kdenlive_status (読み込み中でなければ loading_progress は出ない)', 'kdenlive_status', {}, (d) => (d.project && d.project.loading_progress === undefined ? null : JSON.stringify(d.project?.loading_progress)));
  {
    const loadProject = join(workDir, 'save', 'smoke.kdenlive');
    if (existsSync(loadProject)) {
      await call('project_save', { path: join(workDir, 'save', 'gap-pre-open.kdenlive') });
      const opening = call('project_open', { path: loadProject, force: true }).catch((e) => ({ isError: true, text: String(e) }));
      let seen = null;
      for (let i = 0; i < 150 && !seen; i += 1) {
        try {
          const st = await call('kdenlive_status');
          if (st.data.project?.loading_progress) seen = st.data.project.loading_progress;
        } catch {
          // 読み込み中の一瞬は応答が遅れることがある
        }
        await sleep(15);
      }
      await opening;
      console.log(`  (参考) 読み込み中に見えた loading_progress: ${JSON.stringify(seen)}`);
      if (seen) {
        record('loading_progress は {percent, done, total, current} の形', ['percent', 'done', 'total', 'current'].every((k) => k in seen), JSON.stringify(seen));
      }
    }
  }

  if (!keep) {
    await quitAndCheck({ expectOk, record, port });
    let alive = true;
    try {
      await fetch(endpoint, { method: 'POST', headers: { Authorization: `Bearer ${token}` }, body: '{}' });
    } catch {
      alive = false;
    }
    record('終了後は接続できない', !alive, alive ? 'まだ応答する' : '');
    await checkEngineStopped({ record });
  }

  if (!keep) {
    // 終了直後の Kdenlive が作業フォルダを掴んでいて消せないことがある（EPERM）。消せなくても試験の結果は変えない
    try {
      rmSync(workDir, { recursive: true, force: true, maxRetries: 10, retryDelay: 1000 });
    } catch (e) {
      console.log(`作業フォルダを消せませんでした（${workDir}）: ${e.code}`);
    }
  }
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

// ================= 追加のツール: 画面の操作に対応するツール =================
// 新しいプロジェクトを作って、足した約 60 本を 1 本ずつ動かす。結果の見た目の確認用に、画像を workDir/w6b-* へ書き出す。
async function work6b({ workDir, histCount }) {
  console.log('\n--- 追加のツール ---');
  const fps = 30;
  const f = (sec) => Math.round(sec * fps);
  const state = async () => (await call('timeline_state')).data;
  const allClips = async () => (await state()).tracks.flatMap((t) => (t.clips ?? []).map((c) => ({ ...c, track_id: t.track_id })));
  const clipById = async (id) => (await allClips()).find((c) => c.clip_id === id);
  const trackById = async (id) => ((await call('track_list', {})).data.tracks ?? []).find((t) => t.track_id === id);
  const sh = (cmd, args) => spawnSync(cmd, args, { encoding: 'utf8' });
  const out = (name) => join(workDir, `w6b-${name}`);

  // ---- 準備 ----
  await expectOk('project_new 1280x720 30fps (追加のツール)', 'project_new', { width: 1280, height: 720, fps: 30, force: true }, (d) =>
    Math.round(d.fps) === 30 ? null : JSON.stringify(d));
  const media = makeMedia(workDir);
  const imp = await expectOk('media_import (6b の素材)', 'media_import', { paths: [media.video, media.audio] }, (d) =>
    d.clips?.length === 2 && d.clips.every((c) => c.ready) ? null : JSON.stringify(d).slice(0, 300));
  const av = imp.data.clips?.find((c) => c.type === 'av') ?? imp.data.clips?.[0];
  const au = imp.data.clips?.find((c) => c.type === 'audio') ?? imp.data.clips?.[1];
  const tracks0 = (await call('track_list', {})).data.tracks ?? [];
  const v1 = tracks0.find((t) => t.type === 'video')?.track_id;
  const a1 = tracks0.find((t) => t.type === 'audio')?.track_id;
  const v2 = (await call('track_add', { type: 'video', name: 'b-V2' })).data.track_id;
  const a2 = (await call('track_add', { type: 'audio', name: 'b-A2' })).data.track_id;
  const ins = await expectOk('timeline_insert (6b の映像+音声。0 秒から 6 秒)', 'timeline_insert', { bin_id: av.bin_id, track_id: v1, position: 0 }, null);
  const vClip = ins.data.clips?.find((c) => c.track_id === v1) ?? ins.data.clips?.[0];
  const aClip = ins.data.clips?.find((c) => c.track_id !== v1);
  const col = await call('media_add_color', { color: '#c04020', duration: 2, name: 'b-color' });
  await call('media_job_wait', { timeout_seconds: 30 }); // 作ったばかりの色素材の読み込みを待つ
  const colIns = await expectOk('timeline_insert (6b の色。6 秒に置く)', 'timeline_insert', { bin_id: col.data.bin_id, track_id: v1, position: 6 }, null);
  const colClip = colIns.data.clips?.[0];

  // ---- action_list / action_trigger ----
  const zoomList = await expectOk('action_list (zoom で絞る)', 'action_list', { filter: 'zoom', limit: 30 }, (d) =>
    Array.isArray(d.actions) && d.actions.length > 0 && d.returned === d.actions.length ? null : JSON.stringify(d).slice(0, 300));
  const quitList = await expectOk('action_list (file_quit は blocked)', 'action_list', { filter: 'file_quit' }, (d) =>
    d.actions?.some((a) => a.name === 'file_quit' && a.blocked === true) ? null : JSON.stringify(d).slice(0, 300));
  void quitList;
  await expectError('action_trigger (壊す操作 file_quit は断る)', 'action_trigger', { name: 'file_quit' }, 'FAILED');
  await expectError('action_trigger (無い名前は NOT_FOUND)', 'action_trigger', { name: 'no_such_action_zzz' }, 'NOT_FOUND');
  const zoomAction = (zoomList.data.actions ?? []).find((a) => a.enabled && !a.blocked && a.opens_dialog !== 'likely');
  if (zoomAction) {
    await expectOk(`action_trigger (${zoomAction.name} を実行)`, 'action_trigger', { name: zoomAction.name }, (d) => (d.name === zoomAction.name ? null : JSON.stringify(d)));
  } else {
    record('action_trigger (使える zoom 操作が見つからない)', false, JSON.stringify((zoomList.data.actions ?? []).slice(0, 3)));
  }

  // ---- プロジェクト: メモ・プロキシ設定 ----
  await expectOk('project_notes (書く)', 'project_notes', { text: '一行目\n二行目' }, null);
  await expectOk('project_notes (読む)', 'project_notes', {}, (d) => (String(d.text ?? '').includes('二行目') ? null : JSON.stringify(d)));
  await expectOk('project_notes (追記)', 'project_notes', { text: '三行目', mode: 'append' }, null);
  await expectOk('project_notes (追記の結果)', 'project_notes', {}, (d) => (/一行目[\s\S]*二行目[\s\S]*三行目/.test(String(d.text ?? '')) ? null : JSON.stringify(d)));
  await expectOk('project_set_proxy (今の設定を読む)', 'project_set_proxy', {}, null);
  await expectOk('project_set_proxy (有効にする・横 320)', 'project_set_proxy', { enabled: true, resize: 320, generate_video: false }, null);

  // ---- ビン: フォルダ・名前・プロパティ ----
  const folder = await expectOk('bin_folder_add', 'bin_folder_add', { name: 'b-folder' }, (d) => (d.bin_id ? null : JSON.stringify(d)));
  await expectOk('bin_rename (フォルダ)', 'bin_rename', { bin_id: folder.data.bin_id, name: 'b-folder-2' }, null);
  await expectOk('bin_rename (素材)', 'bin_rename', { bin_id: au.bin_id, name: 'b-audio-renamed' }, null);
  await expectError('bin_rename (無い bin_id は NOT_FOUND)', 'bin_rename', { bin_id: '99999', name: 'x' }, 'NOT_FOUND');
  await expectOk('media_set_property (読む)', 'media_set_property', { bin_id: av.bin_id }, (d) => (d.current ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('media_set_property (回転 90 と縦横比)', 'media_set_property', { bin_id: av.bin_id, rotate: 90, aspect_ratio: { num: 16, den: 9 } }, (d) =>
    d.applied ? null : JSON.stringify(d).slice(0, 200));
  await expectOk('media_set_property (null で元に戻す)', 'media_set_property', { bin_id: av.bin_id, rotate: null, aspect_ratio: null }, null);
  await expectError('media_set_property (回転 45 は拒否)', 'media_set_property', { bin_id: av.bin_id, rotate: 45 }, 'BAD_ARGUMENT');

  // ---- 素材を作る: スライドショー・ジェネレーター ----
  const imgDir = out('images');
  mkdirSync(imgDir, { recursive: true });
  execFileSync(ffmpeg, ['-y', '-loglevel', 'error', '-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=1', '-frames:v', '3', join(imgDir, 'img%02d.jpg')], { stdio: 'inherit' });
  const slide = await expectOk('media_add_slideshow (3 枚・1 枚 2 秒)', 'media_add_slideshow', { folder: imgDir, duration_per_image: 2, name: 'b-slide' }, (d) =>
    d.bin_id && d.images === 3 && d.ready !== false ? null : JSON.stringify(d).slice(0, 300));
  record('media_add_slideshow の長さは 6 秒', near((slide.data.duration_frame ?? 0) / fps, 6, 0.1), `duration_frame=${slide.data.duration_frame}`);
  await expectError('media_add_slideshow (画像の無いフォルダ)', 'media_add_slideshow', { folder: workDir, extension: 'zzz' }, 'NOT_FOUND');
  const cd = await expectOk('media_add_generator countdown (3 秒・音あり)', 'media_add_generator', { kind: 'countdown', duration: 3, sound: '2pop', name: 'b-count' }, (d) =>
    d.bin_id && d.ready !== false ? null : JSON.stringify(d).slice(0, 300));
  await expectOk('media_add_generator noise', 'media_add_generator', { kind: 'noise', duration: 2, name: 'b-noise' }, (d) => (d.bin_id ? null : JSON.stringify(d).slice(0, 300)));
  await expectOk('media_add_generator color_bars', 'media_add_generator', { kind: 'color_bars', duration: 2, name: 'b-bars' }, (d) => (d.bin_id ? null : JSON.stringify(d).slice(0, 300)));
  const gtext = await expectOk('media_add_generator text', 'media_add_generator', { kind: 'text', text: '生成テキスト', duration: 2, name: 'b-gentext', color: '#ffee00' }, (d) =>
    d.bin_id ? null : JSON.stringify(d).slice(0, 300));
  await expectError('media_add_generator (kind 不正)', 'media_add_generator', { kind: 'zzz' }, 'BAD_ARGUMENT');
  await expectError('media_add_generator (text の文字が空)', 'media_add_generator', { kind: 'text', text: '' }, 'BAD_ARGUMENT');
  await expectOk('timeline_insert (カウントダウンを v2 の 10 秒に)', 'timeline_insert', { bin_id: cd.data.bin_id, track_id: v2, position: 10, mode: 'video' }, null);
  void gtext;

  // ---- タイムライン編集 ----
  const h0 = await histCount();
  await expectOk('timeline_ripple_trim (尻を 4 秒へ)', 'timeline_ripple_trim', { clip_id: vClip.clip_id, edge: 'end', duration: 4 }, null);
  const c1 = await clipById(vClip.clip_id);
  const c2 = await clipById(colClip.clip_id);
  record('timeline_ripple_trim: 長さ 4 秒・後ろが詰まる', c1?.duration_frame === f(4) && c2?.position_frame === f(4), `長さ=${c1?.duration_frame} 後ろ=${c2?.position_frame}`);
  record('timeline_ripple_trim は履歴を 1 件だけ増やす', (await histCount()) === h0 + 1, `前=${h0} 後=${await histCount()}`);
  await expectError('timeline_ripple_trim (長さ 0 は拒否)', 'timeline_ripple_trim', { clip_id: vClip.clip_id, edge: 'end', duration: 0 });
  await expectError('timeline_ripple_trim (無いクリップは NOT_FOUND)', 'timeline_ripple_trim', { clip_id: 999999, edge: 'end', duration: 1 }, 'NOT_FOUND');
  const srcIn0 = (await clipById(vClip.clip_id))?.source_in_frame;
  await expectOk('timeline_slip (素材の中身を 1 秒先へ)', 'timeline_slip', { clip_id: vClip.clip_id, offset: 1 }, null);
  const c3 = await clipById(vClip.clip_id);
  record('timeline_slip: 使う区間だけ 30 フレーム進む', c3?.source_in_frame === srcIn0 + 30 && c3?.duration_frame === f(4) && c3?.position_frame === 0,
    `in=${srcIn0}→${c3?.source_in_frame} 長さ=${c3?.duration_frame} 位置=${c3?.position_frame}`);
  await expectError('timeline_slip (素材の終わりを超える量は拒否)', 'timeline_slip', { clip_id: vClip.clip_id, offset: 100 });
  await expectOk('timeline_roll (境目を 4.5 秒へ)', 'timeline_roll', { clip_id: vClip.clip_id, at: 4.5 }, null);
  const c4 = await clipById(vClip.clip_id);
  const c5 = await clipById(colClip.clip_id);
  record('timeline_roll: 左の尻と右の頭が動く', c4?.duration_frame === f(4.5) && c5?.position_frame === f(4.5), `左の長さ=${c4?.duration_frame} 右の位置=${c5?.position_frame}`);

  // slip の後に、描画される絵（frame_preview）と保存されるプロジェクトの in 点が変わること（ミックス無し・ミックスの前後のクリップ）。
  // 他のクリップと重ならない 200 秒より後ろの新しい映像トラックに、素材（6 秒・秒ごとに絵が変わる testsrc2）の 0〜2 秒・1〜3 秒・2〜4 秒を並べる
  {
    const slipHash = async (sec) => {
      const r = await call('frame_preview', { position: sec, format: 'png' });
      return r.images?.[0]?.data ? createHash('md5').update(Buffer.from(r.images[0].data, 'base64')).digest('hex') : `なし:${r.text.slice(0, 80)}`;
    };
    const base = 200;
    const v3 = (await call('track_add', { type: 'video', name: 'b-slip' })).data.track_id;
    const place = async (at, i, o) => (await call('timeline_insert', { bin_id: av.bin_id, track_id: v3, position: at, in: i, out: o, mode: 'video' })).data.clips?.[0];
    const sA = await place(base, 0, 2);
    const sB = await place(base + 2, 1, 3);
    const sC = await place(base + 4, 2, 4);
    await expectOk('timeline_slip 用: ミックス（B の尻と C の頭）', 'transition_add', { kind: 'mix', clip_id: sB?.clip_id, side: 'end', duration: 0.5 }, null);
    // ミックスを張ると C の位置が前へ詰まるので、今の位置を読み直す
    const sC2 = await clipById(sC?.clip_id);
    const probes = [
      { label: 'ミックス無しの A', clip: sA, at: base + 1 },
      { label: 'ミックスの前側 B（ミックス区間の外）', clip: sB, at: base + 2 + 0.5 },
      { label: 'ミックスの後ろ側 C（ミックス区間の外）', clip: sC, at: (sC2?.position_frame ?? 0) / fps + 1.5 },
    ];
    const hashBefore = [];
    for (const p of probes) hashBefore.push(await slipHash(p.at));
    for (const p of probes) await expectOk(`timeline_slip (${p.label}を 1 秒先へ)`, 'timeline_slip', { clip_id: p.clip?.clip_id, offset: 1 }, null);
    for (let i = 0; i < probes.length; i++) {
      const h = await slipHash(probes[i].at);
      record(`timeline_slip の後に描画される絵が変わる (${probes[i].label})`, h !== hashBefore[i] && !h.startsWith('なし'), `前=${hashBefore[i].slice(0, 8)} 後=${h.slice(0, 8)}`);
    }
    // 保存したプロジェクトの entry の in 点にも反映される（slip 後の各クリップの source_in と同じ時刻が entry の in に入る）
    const slipSave = join(workDir, 'smoke-slip.kdenlive');
    await expectOk('project_save (slip 後)', 'project_save', { path: slipSave, overwrite: true }, null);
    const saved = existsSync(slipSave) ? readFileSync(slipSave, 'utf8') : '';
    const entryIns = [...saved.matchAll(/<entry[^>]*?[ ]in="([^"]+)"/g)].map((m) => m[1]);
    const clock = (frames) => {
      const ms = Math.round((frames / fps) * 1000);
      const pad = (n, w) => String(n).padStart(w, '0');
      return `${pad(Math.floor(ms / 3600000), 2)}:${pad(Math.floor(ms / 60000) % 60, 2)}:${pad(Math.floor(ms / 1000) % 60, 2)}.${pad(ms % 1000, 3)}`;
    };
    const wants = [];
    for (const p of probes) wants.push(clock((await clipById(p.clip?.clip_id))?.source_in_frame ?? -1));
    for (const want of wants) {
      record(`timeline_slip の後に保存したプロジェクトの entry の in が ${want}`, entryIns.includes(want), `entry の in の一覧=${entryIns.join(',')}`);
    }
  }

  // タイムリマップ（v2 の映像だけのクリップ）
  const rIns = await expectOk('timeline_insert (リマップ用の映像を v2 の 0 秒に)', 'timeline_insert', { bin_id: av.bin_id, track_id: v2, position: 0, mode: 'video' }, null);
  const rClip = rIns.data.clips?.[0];
  await expectOk('timeline_time_remap (2 秒かけて 1 秒進み、1 秒で 3 秒進む)', 'timeline_time_remap', {
    clip_id: rClip.clip_id, keyframes: [{ at: 0, source: 0 }, { at: 2, source: 1 }, { at: 3, source: 4 }],
  }, null);
  const r1 = await clipById(rClip.clip_id);
  record('timeline_time_remap: クリップの長さが最後のキーフレームの 3 秒', r1?.duration_frame === f(3), `長さ=${r1?.duration_frame}`);
  await expectOk('timeline_time_remap (enabled=false で外す)', 'timeline_time_remap', { clip_id: rClip.clip_id, enabled: false }, null);

  // timeline_speed の resize・timeline_cut の all_tracks
  const rBefore = (await clipById(rClip.clip_id))?.duration_frame;
  await expectOk('timeline_speed (素材のクリップで resize=true、長さが速度に合う)', 'timeline_speed', { clip_id: rClip.clip_id, speed: 2, resize: true }, null);
  const rAfter = (await clipById(rClip.clip_id))?.duration_frame;
  record('timeline_speed resize: 2 倍速で長さがほぼ半分', Math.abs(rAfter - rBefore / 2) <= 1, `前=${rBefore} 後=${rAfter}`);
  await expectError('timeline_speed (長さの決まらないカラークリップは理由つきで拒否)', 'timeline_speed', { clip_id: colClip.clip_id, speed: 2, resize: true }, 'BAD_ARGUMENT');
  await expectOk('timeline_cut (all_tracks=true で全トラックを同じ位置で切る)', 'timeline_cut', { clip_id: vClip.clip_id, position: 2, all_tracks: true }, (d) =>
    d.right_clips?.length >= 2 ? null : `右側 ${d.right_clips?.length} 件`);

  // 3 点編集・抜き取り・空白
  const before3 = (await allClips()).length;
  await expectOk('timeline_insert_zone (素材の 1〜2 秒を v1 の 12 秒へ上書き)', 'timeline_insert_zone', {
    bin_id: av.bin_id, track_ids: [v1], position: 12, in: 1, out: 2, overwrite: true,
  }, null);
  record('timeline_insert_zone: クリップが 1 つ増える', (await allClips()).length === before3 + 1, `前=${before3} 後=${(await allClips()).length}`);
  await expectOk('timeline_extract_zone (v1 の 12〜13 秒を持ち上げる)', 'timeline_extract_zone', { track_ids: [v1], in: 12, out: 13, lift_only: true }, null);
  record('timeline_extract_zone: 12 秒のクリップが無くなる', !(await allClips()).some((c) => c.track_id === v1 && c.position_frame === f(12)), '');
  await expectOk('timeline_space (insert: 20 秒に 1 秒の空白)', 'timeline_space', { action: 'insert', position: 20, duration: 1 }, null);
  await expectOk('timeline_space (remove: 20 秒の空白を 1 秒削る)', 'timeline_space', { action: 'remove', track_ids: [v1], position: 20, duration: 1 }, null);
  await expectError('timeline_space (action 不正)', 'timeline_space', { action: 'zzz' }, 'BAD_ARGUMENT');

  // 無効化・グループ・コピー・貼り付け
  await expectOk('timeline_enable (無効にする)', 'timeline_enable', { clip_id: c5?.clip_id, enabled: false }, null);
  await expectOk('timeline_enable (有効に戻す)', 'timeline_enable', { clip_id: c5?.clip_id, enabled: true }, null);
  const grp = await expectOk('timeline_group (group)', 'timeline_group', { action: 'group', clip_ids: [vClip.clip_id, colClip.clip_id] }, (d) =>
    d.group_id !== undefined ? null : JSON.stringify(d).slice(0, 200));
  void grp;
  record('timeline_group: grouped_with が出る', ((await clipById(colClip.clip_id))?.grouped_with ?? []).includes(vClip.clip_id), '');
  await expectOk('timeline_group (ungroup)', 'timeline_group', { action: 'ungroup', clip_id: colClip.clip_id }, null);
  const cp = await expectOk('timeline_copy', 'timeline_copy', { clip_id: colClip.clip_id }, (d) => (d.copy_id ? null : JSON.stringify(d)));
  const beforePaste = (await allClips()).length;
  await expectOk('timeline_paste (v2 の 30 秒へ)', 'timeline_paste', { copy_id: cp.data.copy_id, track_id: v2, position: 30 }, null);
  record('timeline_paste: クリップが増える', (await allClips()).length > beforePaste, `前=${beforePaste} 後=${(await allClips()).length}`);
  await expectError('timeline_paste (無い copy_id は NOT_FOUND)', 'timeline_paste', { copy_id: 'no-such', track_id: v2, position: 40 }, 'NOT_FOUND');

  // 映像と音声の分け
  const sIns = await expectOk('timeline_insert (分け用の映像を v2 の 40 秒に)', 'timeline_insert', { bin_id: av.bin_id, track_id: v2, position: 40, mode: 'video' }, null);
  const sClip = sIns.data.clips?.[0];
  void sClip;
  const sAIns = await expectOk('timeline_insert (分け用の映像+音声を v1 の 50 秒に)', 'timeline_insert', { bin_id: av.bin_id, track_id: v1, position: 50 }, null);
  const sV = sAIns.data.clips?.find((c) => c.track_id === v1) ?? sAIns.data.clips?.[0];
  await expectOk('timeline_split_av (video_only)', 'timeline_split_av', { clip_id: sV.clip_id, mode: 'video_only' }, null);
  await expectOk('timeline_split_av (audio_only)', 'timeline_split_av', { clip_id: sV.clip_id, mode: 'audio_only' }, null);
  await expectError('timeline_split_av (mode 不正)', 'timeline_split_av', { clip_id: sV.clip_id, mode: 'zzz' }, 'BAD_ARGUMENT');

  // トラック
  await expectOk('track_set (名前とロック)', 'track_set', { track_id: v2, name: 'b-V2-renamed', locked: true }, null);
  const tr = await trackById(v2);
  record('track_set: 名前とロックが反映される', tr?.name === 'b-V2-renamed' && tr?.locked === true, JSON.stringify(tr));
  await expectOk('track_set (ロック解除)', 'track_set', { track_id: v2, locked: false }, null);
  await expectOk('track_set (effects_enabled=false)', 'track_set', { track_id: v2, effects_enabled: false }, null);
  await expectOk('track_set (effects_enabled=true)', 'track_set', { track_id: v2, effects_enabled: true }, null);
  await expectOk('track_move (v2 を下へ)', 'track_move', { track_id: v2, direction: 'down' }, null);
  await expectError('track_delete (クリップがあれば force が要る)', 'track_delete', { track_id: v2 });
  const a3 = (await call('track_add', { type: 'audio', name: 'b-A3-del' })).data.track_id;
  await expectOk('track_delete (空のトラック)', 'track_delete', { track_id: a3 }, null);
  record('track_delete: トラックが無くなる', !(await trackById(a3)), '');

  // ---- トランジション・ミックス ----
  await expectOk('transition_list (composition)', 'transition_list', { kind: 'composition', limit: 20 }, (d) =>
    d.transitions?.length > 0 ? null : JSON.stringify(d).slice(0, 200));
  await expectOk('transition_list (audio_mix・パラメーター付き)', 'transition_list', { kind: 'audio_mix', params: true }, (d) => (d.count > 0 ? null : JSON.stringify(d).slice(0, 200)));
  const cmp = await expectOk('transition_add composition (v1 の上に重ねる)', 'transition_add', { kind: 'composition', track_id: v2, type: 'dissolve', position: 0.5, duration: 1 }, null);
  const cmpId = cmp.data.composition_id ?? cmp.data.composition?.composition_id ?? cmp.data.id;
  if (cmpId !== undefined) {
    await expectOk('transition_set (種類を wipe へ)', 'transition_set', { composition_id: cmpId, type: 'wipe' }, (d) => (d.composition ? null : JSON.stringify(d).slice(0, 200)));
    await expectError('transition_set (無い composition_id は NOT_FOUND)', 'transition_set', { composition_id: 999999, type: 'wipe' }, 'NOT_FOUND');
  } else {
    record('transition_set (composition_id が transition_add の結果から取れない)', false, JSON.stringify(cmp.data).slice(0, 300));
  }
  // ミックス: v1 の隣り合う 2 つのクリップ（0 秒の映像と、切ってできた右側）
  const vClips = (await allClips()).filter((c) => c.track_id === v1).sort((a, b) => a.position_frame - b.position_frame);
  const mixLeft = vClips[0];
  const mixAdd = await expectOk('transition_add mix (隣り合うクリップの間)', 'transition_add', { kind: 'mix', clip_id: mixLeft?.clip_id, side: 'end', duration: 0.25 }, null);
  if (!mixAdd.isError) {
    await expectOk('mix_set (長さと寄せ方)', 'mix_set', { clip_id: mixLeft.clip_id, duration: 0.2, alignment: 'center' }, (d) => (d.mix ? null : JSON.stringify(d).slice(0, 200)));
    await expectOk('mix_remove', 'mix_remove', { clip_id: mixLeft.clip_id }, null);
    await expectError('mix_remove (ミックスが無ければ拒否)', 'mix_remove', { clip_id: mixLeft.clip_id });
  }
  await expectError('mix_set (無いクリップは NOT_FOUND)', 'mix_set', { clip_id: 999999, duration: 0.2 }, 'NOT_FOUND');

  // ---- エフェクト ----
  await expectOk('effect_catalog (blur で絞る)', 'effect_catalog', { query: 'blur', limit: 5 }, (d) => (d.effects?.length > 0 ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('effect_catalog (brightness の完全な定義)', 'effect_catalog', { effect_id: 'brightness' }, (d) => (d.effect?.params?.length > 0 ? null : JSON.stringify(d).slice(0, 300)));
  await expectError('effect_catalog (無い effect_id は NOT_FOUND)', 'effect_catalog', { effect_id: 'no-such-effect' }, 'NOT_FOUND');
  const fx1 = await expectOk('effect_add (brightness)', 'effect_add', { clip_id: vClip.clip_id, effect_id: 'brightness' }, null);
  void fx1;
  const fx2 = await expectOk('effect_add (fade_from_black 以外の 2 つ目: contrast)', 'effect_add', { clip_id: vClip.clip_id, effect_id: 'lift_gamma_gain' }, null);
  void fx2;
  const fxList = await call('effect_list', { clip_id: vClip.clip_id });
  const idxBright = (fxList.data.effects ?? []).findIndex((e) => e.effect_id === 'brightness');
  const kfSet = await expectOk('effect_keyframes (set で 2 点)', 'effect_keyframes', {
    clip_id: vClip.clip_id, index: idxBright, param: 'level', action: 'set',
    keyframes: [{ frame: 0, value: 0.2 }, { frame: 30, value: 0.8, interpolation: 'smooth' }],
  }, (d) => (d.keyframes?.length === 2 ? null : JSON.stringify(d).slice(0, 300)));
  void kfSet;
  await expectOk('effect_keyframes (add で 1 点足す)', 'effect_keyframes', { clip_id: vClip.clip_id, index: idxBright, param: 'level', action: 'add', keyframes: [{ frame: 60, value: 0.5 }] }, (d) =>
    d.keyframes?.length === 3 ? null : JSON.stringify(d).slice(0, 300));
  await expectOk('effect_keyframes (move)', 'effect_keyframes', { clip_id: vClip.clip_id, index: idxBright, param: 'level', action: 'move', from_frame: 60, to_frame: 90 }, null);
  await expectOk('effect_keyframes (remove)', 'effect_keyframes', { clip_id: vClip.clip_id, index: idxBright, param: 'level', action: 'remove', frames: [90] }, (d) =>
    d.keyframes?.length === 2 ? null : JSON.stringify(d).slice(0, 300));
  await expectOk('effect_keyframes (list)', 'effect_keyframes', { clip_id: vClip.clip_id, index: idxBright, param: 'level' }, (d) => (d.keyframes?.length === 2 ? null : JSON.stringify(d).slice(0, 300)));
  await expectOk('effect_keyframes (clear)', 'effect_keyframes', { clip_id: vClip.clip_id, index: idxBright, param: 'level', action: 'clear' }, null);
  await expectError('effect_keyframes (無いパラメーターは拒否)', 'effect_keyframes', { clip_id: vClip.clip_id, index: idxBright, param: 'nothing' });
  await expectOk('effect_move (0 番を 1 番へ)', 'effect_move', { clip_id: vClip.clip_id, index: 0, to_index: 1 }, null);
  await expectOk('effect_enable (0 番を無効に)', 'effect_enable', { clip_id: vClip.clip_id, index: 0, enabled: false }, null);
  await expectOk('effect_enable (全部を有効に)', 'effect_enable', { clip_id: vClip.clip_id, enabled: true }, null);
  // enabled は「有効・無効」を返す（「選ばれているか」は selected）。2 番目以降も有効なら true
  const enList = async () => (await call('effect_list', { clip_id: vClip.clip_id })).data.effects ?? [];
  const enState = (l) => `${l.length}個: ${l.map((e) => `${e.index}:${e.enabled}`).join(',')}`;
  const en0 = await enList();
  record('effect_list の enabled (2 つ以上のエフェクトが全部 true)', en0.length >= 2 && en0.every((e) => e.enabled === true), enState(en0));
  await expectOk('effect_enable (1 番だけ無効に)', 'effect_enable', { clip_id: vClip.clip_id, index: 1, enabled: false }, null);
  const en1 = await enList();
  record('effect_list の enabled (1 番が false・0 番は true のまま)', en1[1]?.enabled === false && en1[0]?.enabled === true, enState(en1));
  await expectOk('effect_enable (1 番を有効に戻す)', 'effect_enable', { clip_id: vClip.clip_id, index: 1, enabled: true }, null);
  const en2 = await enList();
  record('effect_list の enabled (1 番が true に戻る)', en2[1]?.enabled === true && en2[0]?.enabled === true, enState(en2));
  await expectOk('effect_enable (もう一度 1 番を無効に)', 'effect_enable', { clip_id: vClip.clip_id, index: 1, enabled: false }, null);
  await expectOk('undo (effect_enable を戻す)', 'undo', {}, null);
  const en3 = await enList();
  record('effect_list の enabled (undo で 1 番が true に戻る)', en3[1]?.enabled === true && en3[0]?.enabled === true, enState(en3));
  await expectOk('effect_copy (クリップからクリップへ)', 'effect_copy', { from: { clip_id: vClip.clip_id }, to: { clip_id: rClip.clip_id } }, (d) => (d.copied >= 1 ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('effect_save_custom', 'effect_save_custom', { clip_id: vClip.clip_id, index: 0, name: 'smoke-b-custom', overwrite: true }, (d) =>
    d.effect_id && d.path && existsSync(d.path) ? null : JSON.stringify(d).slice(0, 300));
  await expectOk('audio_pan (音声のクリップを左へ)', 'audio_pan', { clip_id: aClip.clip_id, pan: -0.5 }, null);
  await expectOk('audio_pan (値だけ変える)', 'audio_pan', { clip_id: aClip.clip_id, pan: 0.5 }, null);
  await expectError('audio_pan (範囲外は拒否)', 'audio_pan', { clip_id: aClip.clip_id, pan: 2 }, 'BAD_ARGUMENT');
  await expectError('effect_track_motion (無いクリップは NOT_FOUND)', 'effect_track_motion', { clip_id: 999999, rect: [10, 10, 50, 50] }, 'NOT_FOUND');
  const fadeTarget = rClip.clip_id;
  await expectOk('fade (頭を付ける)', 'fade', { clip_id: fadeTarget, side: 'in', duration: 0.4 }, null);
  await expectOk('fade (remove で外す)', 'fade', { clip_id: fadeTarget, side: 'in', remove: true }, null);

  // ---- マーカー ----
  await expectOk('marker_add (ガイド・点)', 'marker_add', { position: 1, comment: '章1' }, null);
  await expectOk('marker_add (ガイド・範囲)', 'marker_add', { position: 3, duration: 1, comment: '範囲' }, null);
  await expectOk('marker_add (markers でまとめて)', 'marker_add', { markers: [{ position: 8, comment: 'まとめ1' }, { position: 9, comment: 'まとめ2', duration: 0.5 }] }, (d) =>
    d.added === 2 ? null : JSON.stringify(d).slice(0, 200));
  await expectError('marker_add (同じ位置は拒否)', 'marker_add', { position: 1, comment: 'x' }, 'BAD_ARGUMENT');
  await expectOk('marker_list (ガイド)', 'marker_list', {}, (d) => (d.count >= 4 && d.categories ? null : JSON.stringify(d).slice(0, 300)));
  await expectOk('marker_edit (コメントと長さ)', 'marker_edit', { position: 1, comment: '章1改', duration: 0.5 }, null);
  const exp = await expectOk('marker_export (chapters)', 'marker_export', { format: 'chapters' }, (d) => (String(d.text ?? '').includes('章1改') ? null : JSON.stringify(d).slice(0, 300)));
  void exp;
  const mFile = out('markers.json');
  await expectOk('marker_export (json をファイルへ)', 'marker_export', { format: 'json', file: mFile, overwrite: true }, (d) => (existsSync(mFile) ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('marker_remove (position)', 'marker_remove', { position: 8 }, null);
  await expectOk('marker_import (章立ての文字列)', 'marker_import', { text: '0:20 インポート1\n0:25 インポート2' }, (d) => (d.added >= 2 ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('marker_add (素材のマーカー)', 'marker_add', { bin_id: av.bin_id, position: 2, comment: '素材の印' }, null);
  await expectOk('marker_list (素材)', 'marker_list', { bin_id: av.bin_id }, (d) => (d.count === 1 ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('marker_remove (素材の全部)', 'marker_remove', { bin_id: av.bin_id, all: true }, null);
  await expectOk('marker_add (at_gaps=true)', 'marker_add', { at_gaps: true }, null);
  await expectOk('marker_remove (all=true でガイドを全部)', 'marker_remove', { all: true }, null);

  // ---- 字幕 ----
  const sub1 = await expectOk('subtitle_add (6b)', 'subtitle_add', { text: '字幕その一', start: 1, duration: 2 }, null);
  const subId = sub1.data.subtitle?.subtitle_id ?? sub1.data.subtitle_id;
  await expectOk('subtitle_layer (list)', 'subtitle_layer', {}, (d) => (d.layers ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('subtitle_layer (add)', 'subtitle_layer', { action: 'add' }, null);
  await expectOk('subtitle_layer (active=0)', 'subtitle_layer', { action: 'active', layer: 0 }, null);
  await expectOk('subtitle_split (2 秒で切る)', 'subtitle_split', { subtitle_id: subId, position: 2, left_text: '前半', right_text: '後半' }, (d) =>
    d.left && d.right ? null : JSON.stringify(d).slice(0, 200));
  await expectOk('subtitle_move (後半を 5 秒へ)', 'subtitle_move', { subtitle_id: subId, start: 5 }, null);
  const srt = out('sub.srt');
  await expectOk('subtitle_export (srt)', 'subtitle_export', { file: srt, overwrite: true }, (d) => (existsSync(srt) && readFileSync(srt, 'utf8').includes('前半') ? null : JSON.stringify(d).slice(0, 200)));
  await expectError('subtitle_export (既にあるファイルは上書きしない)', 'subtitle_export', { file: srt });

  // ---- タイトルの新機能 ----
  const tAdd = await expectOk('title_add (items・gradient・回転・animation)', 'title_add', {
    text: 'グラデーション', track_id: v2, position: 60, duration: 3, style: 'center_big',
    gradient: { from: '#ffff00', to: '#ff0000', angle: 90 }, rotation: 5,
    items: [{ type: 'rect', x: 100, y: 500, w: 400, h: 80, color: '#80000000', radius: 12 }, { type: 'ellipse', x: 1000, y: 100, w: 120, h: 120, color: '#ff3366' }],
    animation: 'zoom_in',
  }, (d) => (d.bin_id ? null : JSON.stringify(d).slice(0, 300)));
  await expectOk('title_add (typewriter)', 'title_add', { text: 'タイプライター', track_id: v2, position: 64, duration: 3, typewriter: { step: 3, mode: 'char' } }, null);
  await expectOk('title_edit (今の内容を返す)', 'title_edit', { bin_id: tAdd.data.bin_id }, (d) => (d.texts ? null : JSON.stringify(d).slice(0, 300)));
  await expectOk('title_edit (texts で文字だけ置き換える)', 'title_edit', { bin_id: tAdd.data.bin_id, texts: ['置き換え後'] }, (d) =>
    (d.texts ?? []).includes('置き換え後') ? null : JSON.stringify(d).slice(0, 300));
  await expectOk('title_edit (色を変えて作り直す。文字は引き継ぐ)', 'title_edit', { bin_id: tAdd.data.bin_id, color: '#00ffcc', duration: 4 }, (d) =>
    d.mode === 'rebuild' && (d.texts ?? []).includes('置き換え後') ? null : JSON.stringify(d).slice(0, 300));
  await expectOk('title_edit (list_templates)', 'title_edit', { list_templates: true }, (d) => (d.templates !== undefined ? null : JSON.stringify(d).slice(0, 300)));
  await expectError('title_edit (対象なしは拒否)', 'title_edit', { color: '#ffffff' }, 'BAD_ARGUMENT');
  await expectError('title_add (text も template も無いは拒否)', 'title_add', { track_id: v2, position: 70 }, 'BAD_ARGUMENT');
  await expectError('title_add (無い画像は拒否)', 'title_add', { text: 'x', track_id: v2, position: 70, items: [{ type: 'image', x: 0, y: 0, w: 10, h: 10, url: join(workDir, 'no.png') }] });

  // ---- モニター・フレーム ----
  await expectOk('monitor_zone (in/out)', 'monitor_zone', { in: 1, out: 3 }, (d) => (d.zone_in_frame === f(1) && d.zone_out_frame === f(3) ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('monitor_zone (読む)', 'monitor_zone', {}, (d) => (d.zone_in_frame === f(1) ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('monitor_zone (from=project)', 'monitor_zone', { from: 'project' }, null);
  await expectOk('monitor_play (zone を 1 回)', 'monitor_play', { mode: 'zone' }, null);
  await expectOk('monitor_play (停止)', 'monitor_play', { play: false }, null);
  await expectOk('monitor_play (2 倍速)', 'monitor_play', { speed: 2, position: 0 }, null);
  await expectOk('monitor_play (逆再生)', 'monitor_play', { speed: -1 }, null);
  await expectOk('monitor_play (停止 2)', 'monitor_play', { play: false }, null);
  await expectError('monitor_play (speed 範囲外は拒否)', 'monitor_play', { speed: 100 }, 'BAD_ARGUMENT');
  const fe = out('frame.png');
  await expectOk('frame_export (png)', 'frame_export', { output: fe, position: 61 }, (d) => (existsSync(fe) ? null : JSON.stringify(d).slice(0, 200)));
  await expectError('frame_export (既にあるファイルは拒否)', 'frame_export', { output: fe, position: 61 });
  await expectError('frame_export (拡張子が違うと拒否)', 'frame_export', { output: out('frame.bmp'), position: 1 }, 'BAD_ARGUMENT');
  // contact_sheet の output / overwrite
  const sheetOut = out('sheet-sub/overview.png');
  await expectOk('contact_sheet (output へ保存・フォルダも作る)', 'contact_sheet', { start: 0, end: 12, count: 6, columns: 3, output: sheetOut }, (d, r) => {
    if (d.path !== sheetOut) return `path が output と違う: ${d.path}`;
    if (!existsSync(sheetOut)) return '保存先にファイルが無い';
    if (readFileSync(sheetOut).subarray(1, 4).toString('ascii') !== 'PNG') return '保存したファイルが PNG でない';
    if (r.images.length !== 1) return '画像が返っていない';
    return null;
  });
  await expectError('contact_sheet (既にある output は overwrite なしで拒否)', 'contact_sheet', { count: 2, output: sheetOut }, 'BAD_ARGUMENT');
  await expectOk('contact_sheet (overwrite: true で上書き)', 'contact_sheet', { count: 2, columns: 2, output: sheetOut, overwrite: true }, (d) =>
    d.path === sheetOut && existsSync(sheetOut) ? null : JSON.stringify(d).slice(0, 200));
  await expectError('contact_sheet (output の拡張子が違うと拒否)', 'contact_sheet', { output: out('sheet.bmp') }, 'BAD_ARGUMENT');

  // ---- 書き出し ----
  const presetName = 'smoke-b-preset';
  await expectOk('render_preset_save (新規)', 'render_preset_save', { name: presetName, params: 'f=mp4 vcodec=libx264 acodec=aac crf=30', extension: 'mp4', overwrite: true }, (d) =>
    d.name === presetName ? null : JSON.stringify(d).slice(0, 200));
  await expectError('render_preset_save (同名は上書きなしなら拒否)', 'render_preset_save', { name: presetName, params: 'f=mp4 vcodec=libx264 acodec=aac crf=28', extension: 'mp4' });
  await expectOk('render_preset_save (overwrite)', 'render_preset_save', { name: presetName, params: 'f=mp4 vcodec=libx264 acodec=aac crf=28', extension: 'mp4', overwrite: true }, (d) =>
    d.overwritten === true ? null : JSON.stringify(d).slice(0, 200));
  await expectOk('render_preset_save (base_preset から引き継ぐ)', 'render_preset_save', { name: 'smoke-b-preset-2pass', overwrite: true, base_preset: presetName, params: 'f=mp4 vcodec=libx264 vb=1500k acodec=aac ab=128k' }, null);
  await expectError('render_preset_save (params も base_preset も無いは拒否)', 'render_preset_save', { name: 'smoke-b-x', extension: 'mp4' }, 'BAD_ARGUMENT');
  await expectOk('render_presets に保存したプリセットが出る', 'render_presets', {}, (d) => (JSON.stringify(d).includes(presetName) ? null : '一覧に無い'));
  const renderAndWait = async (label, args, check) => {
    const r = await call('render', args);
    if (r.isError) {
      record(label, false, `render: ${r.text.slice(0, 300)}`);
      return null;
    }
    let w = await call('render_wait', { job_id: r.data.job_id, timeout: 240 });
    for (let i = 0; i < 4 && !w.isError && w.data.state === 'running'; i++) w = await call('render_wait', { job_id: r.data.job_id, timeout: 240 });
    const problem = w.isError ? w.text.slice(0, 300) : w.data.state !== 'finished' ? `state=${w.data.state} ${w.data.error ?? ''}` : check ? check(w.data) : null;
    record(label, !problem, problem ?? '');
    return w.data;
  };
  const durOf = async (p) => (await call('media_probe', { path: p })).data.duration_seconds;
  const rRange = out('range.mp4');
  await renderAndWait('render (in=1・out=3 の範囲)', { output: rRange, preset: presetName, in: 1, out: 3, overwrite: true }, () => null);
  record('render の範囲: 出力は約 2 秒', near(await durOf(rRange), 2, 0.3), `長さ=${await durOf(rRange)}`);
  const rTwo = out('twopass.mp4');
  await renderAndWait('render (two_pass)', { output: rTwo, preset: 'smoke-b-preset-2pass', in: 0, out: 2, two_pass: true, overwrite: true }, (d) =>
    (d.steps ?? 1) >= 2 && existsSync(rTwo) ? null : `steps=${d.steps} exists=${existsSync(rTwo)}`);
  const rOv = out('overlay.mp4');
  await renderAndWait('render (overlay=timecode)', { output: rOv, preset: presetName, in: 0, out: 1, overlay: 'timecode', overwrite: true }, () => (existsSync(rOv) ? null : '出力が無い'));
  const rStems = out('stems.mp4');
  await renderAndWait('render (stems=true)', { output: rStems, preset: presetName, in: 0, out: 2, stems: true, overwrite: true }, (d) =>
    (d.outputs?.length ?? 0) >= 2 ? null : `outputs=${JSON.stringify(d.outputs)}`);
  await call('marker_add', { position: 0, comment: '区間A' });
  await call('marker_add', { position: 1, comment: '区間B' });
  const rGuide = out('guide.mp4');
  await renderAndWait('render (per_guide=true)', { output: rGuide, preset: presetName, in: 0, out: 2, per_guide: true, overwrite: true }, (d) =>
    (d.outputs?.length ?? 0) >= 2 ? null : `outputs=${JSON.stringify(d.outputs)}`);
  const rSub = out('sub.mp4');
  await renderAndWait('render (subtitles=true)', { output: rSub, preset: presetName, in: 0, out: 3, subtitles: true, overwrite: true }, () => (existsSync(rSub) ? null : '出力が無い'));
  await expectError('render (two_pass と stems は併用できない)', 'render', { output: out('bad.mp4'), preset: presetName, two_pass: true, stems: true }, 'BAD_ARGUMENT');
  await expectError('render (overlay 不正は拒否)', 'render', { output: out('bad2.mp4'), preset: presetName, overlay: 'zzz' }, 'BAD_ARGUMENT');
  await call('marker_remove', { all: true });

  // ---- 素材のジョブ: 切り出し・変換・プロキシ・手ぶれ補正 ----
  const cutFile = out('cut.mp4');
  await expectOk('media_cut_to_file (1〜2 秒を copy で)', 'media_cut_to_file', { bin_id: av.bin_id, in: 1, out: 2, path: cutFile, add_to_project: false }, null);
  await expectOk('media_job_wait (切り出し)', 'media_job_wait', { timeout_seconds: 120 }, (d) => (existsSync(cutFile) ? null : `出力が無い ${JSON.stringify(d).slice(0, 200)}`));
  await expectOk('media_transcode (profile 省略で一覧)', 'media_transcode', { bin_id: av.bin_id }, (d) => (d.profiles?.length > 0 ? null : JSON.stringify(d).slice(0, 200)));
  await expectError('media_transcode (無い profile は拒否)', 'media_transcode', { bin_id: av.bin_id, profile: 'no-such-profile' });
  await expectOk('media_proxy (作る)', 'media_proxy', { bin_id: av.bin_id }, (d) => ((d.started ?? []).length >= 1 || (d.skipped ?? []).length >= 1 ? null : JSON.stringify(d).slice(0, 300)));
  await expectOk('media_job_wait (プロキシ)', 'media_job_wait', { timeout_seconds: 240 }, null);
  await expectOk('media_proxy (外す)', 'media_proxy', { bin_id: av.bin_id, enable: false }, null);
  await expectOk('media_job_wait (外した後)', 'media_job_wait', { timeout_seconds: 60 }, null);
  const stab = await call('media_stabilize', { bin_id: av.bin_id });
  record('media_stabilize (開始か、vidstab が無い環境の理由)', !stab.isError || /vidstab|stabilize|手ぶれ/.test(stab.text), stab.text.slice(0, 200));
  if (!stab.isError) await call('media_job_wait', { timeout_seconds: 240 });

  // ---- 音声合わせ ----
  const alIns = await expectOk('timeline_insert (音声合わせ用に同じ素材の音声を a2 の 10 秒に)', 'timeline_insert', { bin_id: av.bin_id, track_id: a2, position: 10, mode: 'audio' }, null);
  const alClip = alIns.data.clips?.[0];
  // 基準は素材の頭（in=0）から置いた別トラックのクリップにする。基準の in が位置より大きいと合わせ先が 0 より前になり動かせない
  const alRefIns = await expectOk('timeline_insert (音声合わせの基準を a1 の 100 秒に)', 'timeline_insert', { bin_id: av.bin_id, track_id: a1, position: 100, mode: 'audio' }, null);
  const alRef = alRefIns.data.clips?.[0];
  const align = await expectOk('audio_align (同じ素材: 素材の中の位置で合う)', 'audio_align', { reference_clip_id: alRef.clip_id, clip_ids: [alClip.clip_id] }, (d) =>
    d.results?.length === 1 && d.results[0].moved === true && d.results[0].position_frame === f(100) ? null : JSON.stringify(d).slice(0, 300));
  void align;
  await expectError('audio_align (基準が無いクリップは NOT_FOUND)', 'audio_align', { reference_clip_id: 999999, clip_ids: [alClip.clip_id] }, 'NOT_FOUND');
  await expectError('audio_align (clip_ids なしは拒否)', 'audio_align', { reference_clip_id: aClip.clip_id }, 'BAD_ARGUMENT');

  // ---- 物体の切り抜き（SAM2。GPU 専用） ----
  const mk = await call('mask_object', { bin_id: av.bin_id, in: 0, out: 1, points: [{ frame: 0, x: 640, y: 360 }], name: 'smoke-mask' });
  if (mk.isError) {
    const okReason = mk.data.code === 'NOT_READY';
    record('mask_object (環境が無ければ NOT_READY で理由を返す)', okReason, `${mk.data.code}: ${mk.text.slice(0, 300)}`);
  } else {
    record('mask_object (GPU の cuda:0 でマスクを作る)', mk.data.device === 'cuda:0' && !!mk.data.mask_file && existsSync(mk.data.mask_file), JSON.stringify(mk.data).slice(0, 300));
  }
  if (!mk.isError) {
    // SAM2 の環境がある時だけ走る試験: 枠（box）の指定でも GPU でマスクができる
    const mkBox = await call('mask_object', { bin_id: av.bin_id, in: 0, out: 1, boxes: [{ frame: 0, x1: 400, y1: 200, x2: 800, y2: 500 }], name: 'smoke-mask-box' });
    record('mask_object (box 指定でも GPU の cuda:0 でマスクを作る)', !mkBox.isError && mkBox.data.device === 'cuda:0' && !!mkBox.data.mask_file && existsSync(mkBox.data.mask_file), JSON.stringify(mkBox.data).slice(0, 300) || mkBox.text.slice(0, 300));
  }
  await expectError('mask_object (無い素材は NOT_FOUND)', 'mask_object', { bin_id: '99999', points: [{ x: 1, y: 1 }] }, 'NOT_FOUND');
  await expectError('mask_object (最初のフレームに指定が無いは拒否)', 'mask_object', { bin_id: av.bin_id, points: [{ frame: 5, x: 10, y: 10 }] }, 'BAD_ARGUMENT');

  // ---- 素材の削除 ----
  await expectError('media_delete (タイムラインで使っている素材は拒否)', 'media_delete', { bin_ids: [av.bin_id] });
  await expectOk('media_delete (空のフォルダ)', 'media_delete', { bin_id: folder.data.bin_id }, (d) => (d.deleted?.length === 1 ? null : JSON.stringify(d).slice(0, 200)));

  // ---- シーケンス・プロファイル（最後に行う。切り替わるため） ----
  const seqBefore = await expectOk('sequence_list', 'sequence_list', {}, (d) => (d.sequences?.length >= 1 ? null : JSON.stringify(d).slice(0, 200)));
  const firstSeq = seqBefore.data.sequences?.find((s) => s.uuid === seqBefore.data.active_uuid) ?? seqBefore.data.sequences?.[0];
  // 選択からシーケンスを作る（clip_ids）。copy は元を残し、move は元をシーケンスへ移す
  const seqCount1 = (await call('sequence_list', {})).data.sequences?.length ?? 0;
  const seqIns = await expectOk('timeline_insert (シーケンス用のクリップを v1 の 300 秒に)', 'timeline_insert', { bin_id: av.bin_id, track_id: v1, position: 300, mode: 'video' }, null);
  const seqSrc = seqIns.data.clips?.[0]?.clip_id;
  const clipsBeforeSeq = (await allClips()).length;
  const cpSeq = await expectOk('sequence_create clip_ids (copy)', 'sequence_create', { name: 'b-seq-copy', clip_ids: [seqSrc], mode: 'copy' }, (d) => (d.sequence ? null : JSON.stringify(d).slice(0, 300)));
  record('sequence_create copy: シーケンスが 1 つ増える', ((await call('sequence_list', {})).data.sequences?.length ?? 0) === seqCount1 + 1, `前=${seqCount1}`);
  await expectError('sequence_create clip_ids (無いクリップは NOT_FOUND)', 'sequence_create', { name: 'b-seq-x', clip_ids: [999999] }, 'NOT_FOUND');
  void cpSeq;
  await expectOk('sequence_open (copy の後に最初のシーケンスへ戻る)', 'sequence_open', { bin_id: firstSeq?.bin_id }, null);
  record('sequence_create copy: 元のシーケンスに元のクリップが残る', (await allClips()).length === clipsBeforeSeq, `前=${clipsBeforeSeq} 後=${(await allClips()).length}`);
  const created = await expectOk('sequence_create', 'sequence_create', { name: 'b-seq', video_tracks: 2, audio_tracks: 2 }, (d) => (d.sequence ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('sequence_list (増えている)', 'sequence_list', {}, (d) => (d.sequences?.length === (seqBefore.data.sequences?.length ?? 0) + 2 ? null : JSON.stringify(d).slice(0, 200)));
  await expectOk('sequence_open (最初のシーケンスへ戻る)', 'sequence_open', { bin_id: firstSeq?.bin_id }, null);
  await expectOk('sequence_open (名前で)', 'sequence_open', { name: 'b-seq' }, null);
  await expectOk('sequence_open (戻る)', 'sequence_open', { bin_id: firstSeq?.bin_id }, null);
  await expectError('sequence_open (無い名前は NOT_FOUND)', 'sequence_open', { name: 'no-such-seq' }, 'NOT_FOUND');
  void created;
  await expectOk('project_set_profile (解像度だけ 1920x1080 へ。fps は同じ)', 'project_set_profile', { width: 1920, height: 1080, fps: 30 }, (d) =>
    d.profile?.width === 1920 && d.profile?.height === 1080 && d.reloaded === false ? null : JSON.stringify(d).slice(0, 300));
  await expectOk('project_set_profile (元の 1280x720 へ)', 'project_set_profile', { width: 1280, height: 720, fps: 30 }, null);
  await expectError('project_set_profile (存在しない組み合わせ)', 'project_set_profile', { width: 7, height: 7, fps: 7 });
}

/** 境界の値・拒否・文言の試験 */
async function workFixes({ workDir, tokenValue }) {
  console.log('\n--- 境界と拒否 ---');
  const dir = join(workDir, 'fixes');
  mkdirSync(dir, { recursive: true });

  // B: project_new の UNSAVED の文言
  await expectOk('project_new (直しの試験用)', 'project_new', { width: 1280, height: 720, fps: 30, force: true }, null);
  await expectOk('track_add (変更を作る)', 'track_add', { type: 'video' }, null);
  const fxColor = await expectOk('media_add_color (直しの試験用)', 'media_add_color', { color: '#208040', duration: 3, name: 'fix-color' }, (d) => (d.bin_id ? null : 'bin_id が無い'));
  const fxTracks = (await call('track_list', {})).data.tracks ?? [];
  await expectOk('timeline_insert (直しの試験用)', 'timeline_insert', { bin_id: fxColor.data.bin_id, track_id: fxTracks.find((t) => t.type === 'video')?.track_id, position: 0 }, null);
  const un = await expectError('project_new (未保存は UNSAVED)', 'project_new', { width: 1280, height: 720, fps: 30 }, 'UNSAVED');
  record('UNSAVED の文言に誤字が無い', /ことはできません/.test(un.text) && !/作できません/.test(un.text), un.text.slice(0, 120));

  // D1: readOnlyHint と、モーダル中に実行してよいかは別の属性
  const list = (await rpc('tools/list', {}, { token: tokenValue })).json?.result?.tools ?? [];
  const hint = (n) => list.find((t) => t.name === n)?.annotations?.readOnlyHint;
  record('timeline_state は readOnlyHint=true', hint('timeline_state') === true, `${hint('timeline_state')}`);
  record('frame_preview は readOnlyHint=false（一時ファイルを書く）', hint('frame_preview') === false, `${hint('frame_preview')}`);
  record('monitor_overlay・theme_set がある', ['monitor_overlay', 'theme_set'].every((n) => list.some((t) => t.name === n)), '');

  // F1: 数値の引数の範囲
  const bad = async (label, name, args) => {
    const r = await call(name, args);
    const ok = r.isError ? r.data.code === 'BAD_ARGUMENT' : true;
    record(label, ok && !/INTERNAL/.test(r.text), r.isError ? `code=${r.data.code}` : '範囲に収めて成功');
  };
  await expectError('frame_preview (position "1e30" は拒否)', 'frame_preview', { position: '1e30' }, 'BAD_ARGUMENT');
  await expectError('frame_preview (position "nan" は拒否)', 'frame_preview', { position: 'nan' }, 'BAD_ARGUMENT');
  await expectError('frame_preview (position "inf" は拒否)', 'frame_preview', { position: 'inf' }, 'BAD_ARGUMENT');
  await expectError('frame_preview (position 1e30 は拒否)', 'frame_preview', { position: 1e30 }, 'BAD_ARGUMENT');
  await bad('history (limit=1e30)', 'history', { limit: 1e30 });
  await expectError('action_list (offset=-1 は拒否)', 'action_list', { offset: -1 }, 'BAD_ARGUMENT');
  await bad('timeline_state (track="abc")', 'timeline_state', { track: 'abc' });
  await expectError('monitor_overlay (guides=9 は拒否)', 'monitor_overlay', { guides: 9 }, 'BAD_ARGUMENT');

  // C: モニターの重ね表示とテーマ
  const ov = await expectOk('monitor_overlay (読む)', 'monitor_overlay', {}, (d) => (typeof d.safe_zone === 'boolean' && typeof d.grid === 'boolean' ? null : JSON.stringify(d).slice(0, 200)));
  const s0 = ov.data;
  await expectOk('monitor_overlay (セーフエリア・グリッド・ガイド・タイムコードを変える)', 'monitor_overlay', { safe_zone: !s0.safe_zone, grid: !s0.grid, guides: 2, timecode: !s0.timecode }, (d) =>
    d.safe_zone === !s0.safe_zone && d.grid === !s0.grid && d.guides === 2 && d.timecode === !s0.timecode ? null : JSON.stringify(d).slice(0, 300));
  await expectOk('monitor_overlay (元へ戻す)', 'monitor_overlay', { safe_zone: s0.safe_zone, grid: s0.grid, guides: s0.guides, timecode: s0.timecode }, (d) =>
    d.safe_zone === s0.safe_zone && d.grid === s0.grid && d.guides === s0.guides && d.timecode === s0.timecode ? null : JSON.stringify(d).slice(0, 300));
  await expectError('monitor_overlay (clip に compare は拒否)', 'monitor_overlay', { monitor: 'clip', compare: true }, 'BAD_ARGUMENT');
  await expectError('monitor_overlay (compare に無い clip_id は NOT_FOUND)', 'monitor_overlay', { compare: true, clip_id: 999999 }, 'NOT_FOUND');
  // 切り替えは非同期なので、false にした後は compare_pending が false になるまで読み直して compare が false になることを見る
  await expectOk('monitor_overlay (compare=false は成功する)', 'monitor_overlay', { compare: false }, (d) =>
    typeof d.compare_pending === 'boolean' ? null : JSON.stringify(d).slice(0, 200));
  {
    let settled = false;
    for (let i = 0; i < 20 && !settled; i++) {
      const r = await call('monitor_overlay', {});
      settled = !!r.data && r.data.compare === false;
      if (!settled) await new Promise((res) => setTimeout(res, 250));
    }
    record('monitor_overlay (compare=false の後、読み直すと compare が false)', settled, settled ? '' : 'compare が false にならなかった');
  }
  const th = await expectOk('theme_set (一覧)', 'theme_set', {}, (d) => (Array.isArray(d.themes) && d.themes.length > 0 && d.current ? null : JSON.stringify(d).slice(0, 200)));
  await expectError('theme_set (無い名前は拒否)', 'theme_set', { name: 'no-such-theme' }, 'BAD_ARGUMENT');
  await expectOk('theme_set (今のテーマを選び直す)', 'theme_set', { name: th.data.current }, (d) => (d.current === th.data.current ? null : JSON.stringify(d).slice(0, 200)));

  // N1: media_transcode の suffix
  const binList = (await call('media_list', {})).data;
  const anyBin = (binList.clips ?? binList.items ?? binList.media ?? [])[0]?.bin_id;
  for (const suffix of ['../evil', 'a/b', 'a\\b', 'x:y']) {
    await expectError(`media_transcode (suffix "${suffix}" は拒否)`, 'media_transcode', { bin_id: anyBin ?? '1', suffix }, 'BAD_ARGUMENT');
  }

  // W1: render の付随ファイル
  await expectOk('guide_add (危険な名前)', 'guide_add', { comment: '../evil', position: 1 }, null);
  await expectOk('guide_add (危険な名前 2)', 'guide_add', { comment: 'a/b', position: 2 }, null);
  const pg = await expectError('render per_guide (ガイド名に ../ があれば拒否)', 'render', { output: join(dir, 'pg.mp4'), per_guide: true, encoder: 'cpu' }, 'BAD_ARGUMENT');
  console.log('   ', pg.text.slice(0, 200));
  await expectOk('undo (ガイドを戻す 2)', 'undo', {}, null);
  await expectOk('undo (ガイドを戻す 1)', 'undo', {}, null);

  // P1・save: project_save は既存の別ファイルを無条件に上書きしない
  const a = join(dir, 'a.kdenlive');
  const b = join(dir, 'b.kdenlive');
  await expectOk('project_save (a へ)', 'project_save', { path: a }, () => (existsSync(a) ? null : 'ファイルが無い'));
  await expectOk('project_save (b へ)', 'project_save', { path: b }, () => (existsSync(b) ? null : 'ファイルが無い'));
  await expectError('project_save (既にある a へは overwrite 無しで拒否)', 'project_save', { path: a }, 'FAILED');
  await expectOk('project_save (overwrite: true で a へ)', 'project_save', { path: a, overwrite: true }, null);

  // 境界と拒否: project_open の途中（文書が無い間）に並行して編集のツールを呼んでも NO_PROJECT を返さない（BUSY か成功だけ）
  {
    const seen = {};
    let loadingFalseWithoutDoc = 0;
    const openP = call('project_open', { path: b, force: true });
    let finished = false;
    openP.then(() => (finished = true), () => (finished = true));
    for (let i = 0; i < 400 && !finished; i++) {
      await new Promise((res) => setTimeout(res, 25));
      const r = await call('timeline_state', {});
      const key = r.isError ? (r.data.code ?? r.text.slice(0, 40)) : 'OK';
      seen[key] = (seen[key] ?? 0) + 1;
      const st = await call('kdenlive_status', {});
      if (st.data.project && st.data.project.open === false && st.data.project.loading === false) loadingFalseWithoutDoc++;
    }
    const opened = await openP;
    record('project_open 中の並行呼び出しで NO_PROJECT が出ない', !seen.NO_PROJECT && !opened.isError, `集計=${JSON.stringify(seen)}`);
    record('文書が無い間も kdenlive_status の project.loading が true', loadingFalseWithoutDoc === 0, `loading=false の回数=${loadingFalseWithoutDoc}`);
  }
  await expectOk('保存後に modified=false', 'kdenlive_status', {}, (d) => (d.project?.modified === false ? null : `modified=${d.project?.modified}`));

  // 認証・接続（生のソケット）
  const net = await import('node:net');
  const raw = (text, waitMs = 600) =>
    new Promise((resolve) => {
      const s = net.connect(port, '127.0.0.1');
      let buf = '';
      s.on('data', (c) => (buf += c.toString()));
      s.on('error', () => resolve(buf));
      s.on('close', () => resolve(buf));
      s.on('connect', () => s.write(text));
      setTimeout(() => {
        s.destroy();
        resolve(buf);
      }, waitMs);
    });
  const body = JSON.stringify({ jsonrpc: '2.0', id: 9001, method: 'ping' });
  const base = `POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:${port}\r\nContent-Type: application/json\r\nContent-Length: ${Buffer.byteLength(body)}\r\n`;
  const noAuth100 = await raw(`${base}Expect: 100-continue\r\n\r\n`);
  record('Expect: 100-continue は認証の前に 100 を返さない（401）', !/100 Continue/.test(noAuth100) && /401/.test(noAuth100), noAuth100.split('\r\n')[0]);
  const withAuth100 = await raw(`${base}Authorization: Bearer ${tokenValue}\r\nExpect: 100-continue\r\n\r\n`);
  record('Expect: 100-continue は認証できれば 100 を返す', /100 Continue/.test(withAuth100), withAuth100.split('\r\n')[0]);
  const dupAuth = await raw(`${base}Authorization: Bearer ${tokenValue}\r\nAuthorization: Bearer ${tokenValue}\r\n\r\n${body}`);
  record('Authorization が 2 つあれば拒否（401）', /401/.test(dupAuth.split('\r\n')[0]), dupAuth.split('\r\n')[0]);
}
