// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
//
// VOICEVOX の読み上げと、立ち絵の口パクの疎通試験。Node の標準機能だけで動く。
//
// 単体で動かす（起動中の Kdenlive に対して。VOICEVOX のエンジンは窓口が起動して GPU で動かす）:
//   node tools/ai-control-smoke/smoke_tts.mjs [--port 8767] [--ffmpeg <ffmpeg.exe>] [--keep]
// エンジンが無い環境の試験（KDENLIVE_AI_VOICEVOX_ENGINE に存在しないパスを入れて起動した Kdenlive に対して）:
//   node tools/ai-control-smoke/smoke_tts.mjs --tts-env missing
//
// smoke.mjs からは `import { workTts, checkEngineStopped } from './smoke_tts.mjs'` で呼ぶ（接続・記録の関数は smoke.mjs のものを渡す）。
//
// 立ち絵の差分の画像は、この試験のためだけの単色の PNG（ffmpeg の color ソース。素材ではなく試験の入力）。

import { execFileSync } from 'node:child_process';
import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync } from 'node:fs';
import { homedir, tmpdir } from 'node:os';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';
import { quitAndCheck } from './smoke_exit.mjs';

const WAV_RATE = 24000;

function runningCount(imageName) {
  try {
    const out = execFileSync('tasklist', ['/FI', `IMAGENAME eq ${imageName}`, '/NH'], { encoding: 'utf8' });
    return out.split('\n').filter((line) => line.toLowerCase().startsWith(imageName.toLowerCase())).length;
  } catch {
    return -1;
  }
}

/** 試験を始める前の run.exe の数（利用者のアプリが起動したエンジンは数に入るので、増えていないことで見る） */
let engineProcessesAtStart = -1;

function wavInfo(path) {
  const b = readFileSync(path);
  return {
    riff: b.toString('ascii', 0, 4),
    wave: b.toString('ascii', 8, 12),
    channels: b.readUInt16LE(22),
    rate: b.readUInt32LE(24),
    bits: b.readUInt16LE(34),
    size: b.length,
    seconds: (b.length - 44) / (b.readUInt32LE(24) * 2 * b.readUInt16LE(22)),
  };
}

/** app_quit の後に呼ぶ。窓口が起動したエンジン（run.exe）が残っていないこと */
export async function checkEngineStopped(ctx) {
  await new Promise((r) => setTimeout(r, 3000));
  const now = runningCount('run.exe');
  ctx.record('Kdenlive の終了で、窓口が起動したエンジン（run.exe）も止まる', engineProcessesAtStart >= 0 && now <= engineProcessesAtStart, `開始時=${engineProcessesAtStart} 終了後=${now}`);
}

export async function workTts(ctx) {
  const { call, expectOk, expectError, record, workDir, ffmpeg } = ctx;
  console.log('\n--- 読み上げと立ち絵 ---');
  const fps = 30;
  const state = async () => (await call('timeline_state')).data;
  const allClips = async () => (await state()).tracks.flatMap((t) => (t.clips ?? []).map((c) => ({ ...c, track_id: t.track_id })));
  const tracks = async () => (await call('track_list', {})).data.tracks ?? [];
  const histCount = async () => (await call('history', { limit: 1 })).data.count;
  const subtitleCount = async () => (await call('subtitle_list', {})).data.count ?? 0;
  const snapshot = async () => ({ hist: await histCount(), clips: (await allClips()).length, tracks: (await tracks()).length, subs: await subtitleCount() });

  engineProcessesAtStart = runningCount('run.exe');

  // ---- エンジンが無い環境（別の起動で行う） ----
  if (ctx.ttsMode === 'missing') {
    await expectOk('project_new (6c 試験)', 'project_new', { width: 1280, height: 720, fps, force: true }, null);
    await expectError('tts_speakers (エンジンが無ければ NOT_READY)', 'tts_speakers', {}, 'NOT_READY');
    const before = await histCount();
    const r = await expectError('tts_script (エンジンが無ければ NOT_READY)', 'tts_script', { lines: [{ text: 'こんにちは', speaker: 'ずんだもん' }] }, 'NOT_READY');
    record('NOT_READY の理由が日本語で、エンジンの場所と環境変数が分かる', /KDENLIVE_AI_VOICEVOX_ENGINE|run\.exe/.test(r.text ?? ''), (r.text ?? '').slice(0, 200));
    record('失敗しても履歴は増えない', (await histCount()) === before, `前=${before} 後=${await histCount()}`);
    return;
  }

  // ---- 準備 ----
  await expectOk('project_new (6c 試験)', 'project_new', { width: 1280, height: 720, fps, force: true }, (d) => (Math.round(d.fps) === 30 ? null : JSON.stringify(d)));
  const projectPath = join(workDir, 'tts-test.kdenlive');
  await expectOk('project_save (ai-tts の置き場所になるフォルダを決める)', 'project_save', { path: projectPath }, null);
  const ttsDir = join(workDir, 'ai-tts');

  // ---- tts_speakers ----
  const sp = await expectOk('tts_speakers (話者の一覧と口調)', 'tts_speakers', {}, (d) => {
    const z = d.characters?.find((c) => c.name === 'ずんだもん');
    if (!z) return 'ずんだもんがいない';
    if (!z.styles?.some((s) => s.name === 'ノーマル' && s.id === 3)) return 'ノーマル(id=3)が無い';
    if (!/のだ/.test(z.tone ?? '')) return `口調に「のだ」が無い: ${(z.tone ?? '').slice(0, 100)}`;
    return null;
  });
  record('エンジンは窓口が起動し、ログで GPU と確かめられている', sp.data.engine?.gpu_verified === true || sp.data.engine?.started_by_aicontrol === false, JSON.stringify(sp.data.engine ?? {}));
  const sp2 = await expectOk('tts_speakers (query で絞る)', 'tts_speakers', { query: 'めたん', with_tone: false }, (d) =>
    d.characters?.length >= 1 && d.characters.every((c) => c.name.includes('めたん')) ? null : JSON.stringify(d).slice(0, 200));
  void sp2;

  // ---- 読みだけを返す（tts_reading と dry_run）。何も作らない ----
  const beforeRead = await snapshot();
  const readingOf = (d) => {
    const l = d.lines?.[0];
    if (!l?.reading || !l.kana) return `読みが無い: ${JSON.stringify(d).slice(0, 300)}`;
    if (!l.accent_phrases?.length || !l.accent_phrases.every((p) => p.text && Number.isInteger(p.accent))) return `アクセント句が無い: ${JSON.stringify(l).slice(0, 300)}`;
    return null;
  };
  await expectOk('tts_reading (読みとアクセント句)', 'tts_reading', { lines: [{ text: '今日はいい天気なのだ。', speaker: 'ずんだもん' }] }, (d) =>
    readingOf(d) ?? (/キョ[ウオー]/.test(d.lines[0].reading) ? null : d.lines[0].reading));
  await expectOk('tts_script (dry_run は読みだけ)', 'tts_script', {
    dry_run: true, subtitles: true, lines: [{ text: '一行目なのだ。', speaker: 'ずんだもん' }, { text: '二行目です。', speaker: '四国めたん' }],
  }, (d) => readingOf(d) ?? (d.dry_run === true && d.lines.length === 2 ? null : JSON.stringify(d).slice(0, 300)));
  await expectError('tts_reading (無い話者は BAD_ARGUMENT)', 'tts_reading', { lines: [{ text: 'こんにちは', speaker: '存在しない話者' }] }, 'BAD_ARGUMENT');
  const afterRead = await snapshot();
  record('tts_reading と dry_run は、履歴・クリップ・トラック・字幕を変えない', JSON.stringify(beforeRead) === JSON.stringify(afterRead),
    `${JSON.stringify(beforeRead)} → ${JSON.stringify(afterRead)}`);

  // ---- tts_synthesize ----
  const text1 = 'こんにちは、今日はいい天気なのだ。';
  const syn = await expectOk('tts_synthesize (短い文)', 'tts_synthesize', { text: text1, speaker: 'ずんだもん', speed: 1.05 }, (d) => {
    const l = d.lines?.[0];
    if (!l || !existsSync(l.wav_path)) return `wav が無い: ${JSON.stringify(l)}`;
    const w = wavInfo(l.wav_path);
    if (w.riff !== 'RIFF' || w.wave !== 'WAVE' || w.rate !== WAV_RATE || w.channels !== 1 || w.bits !== 16) return `wav の形式が違う: ${JSON.stringify(w)}`;
    if (!(w.seconds > 0.5)) return `長さが短い: ${w.seconds}`;
    if (Math.abs(w.seconds - l.duration_seconds) > 0.01) return `duration_seconds=${l.duration_seconds} と wav の長さ=${w.seconds} が違う`;
    return null;
  });
  const synPath = syn.data.lines?.[0]?.wav_path ?? '';
  record('wav はプロジェクトのフォルダの ai-tts/ にある', synPath.replace(/\\/g, '/').toLowerCase().startsWith(ttsDir.replace(/\\/g, '/').toLowerCase()), synPath);
  await expectOk('tts_synthesize (同じ条件は作り直さない)', 'tts_synthesize', { text: text1, speaker: 'ずんだもん', speed: 1.05 }, (d) =>
    d.lines?.[0]?.cached === true && d.lines[0].wav_path === synPath ? null : JSON.stringify(d.lines?.[0]));
  await expectOk('tts_synthesize (話者を「名前/スタイル」で指定)', 'tts_synthesize', { text: 'あまあまな声なのだ。', speaker: 'ずんだもん/あまあま' }, (d) =>
    d.lines?.[0]?.style === 'あまあま' ? null : JSON.stringify(d.lines?.[0]));
  await expectError('tts_synthesize (無い話者は BAD_ARGUMENT)', 'tts_synthesize', { text: 'こんにちは', speaker: '存在しない話者' }, 'BAD_ARGUMENT');
  await expectError('tts_synthesize (text が無い)', 'tts_synthesize', { speaker: 'ずんだもん' }, 'BAD_ARGUMENT');
  await expectError('tts_wait (無い job_id は NOT_FOUND)', 'tts_wait', { job_id: 'tts-9999' }, 'NOT_FOUND');

  // ---- tts_script（2 行。字幕つき） ----
  const base1 = await snapshot();
  const script2 = await expectOk(
    'tts_script (2 行・字幕つき)',
    'tts_script',
    {
      speaker: 'ずんだもん',
      subtitles: true,
      subtitle_colors: true,
      lines: [
        { text: text1, speaker: 'ずんだもん', speed: 1.05 },
        { text: 'そうですね。散歩に行きましょうか。', speaker: '四国めたん' },
      ],
    },
    (d) => (d.line_count === 2 && d.lines?.length === 2 && d.state === 'finished' ? null : JSON.stringify(d).slice(0, 300)),
  );
  const l2 = script2.data.lines ?? [];
  if (l2.length === 2) {
    const clips = await allClips();
    const c0 = clips.find((c) => c.clip_id === l2[0].clip_id);
    const c1 = clips.find((c) => c.clip_id === l2[1].clip_id);
    record('音声クリップが音声トラックの 0 フレームから順に置かれる', !!c0 && !!c1 && c0.position_frame === 0 && c1.position_frame === l2[1].start_frame && c0.track_id === c1.track_id,
      JSON.stringify({ c0: c0?.position_frame, c1: c1?.position_frame }));
    const gap = (c1?.position_frame ?? 0) - ((c0?.position_frame ?? 0) + (c0?.duration_frame ?? 0));
    record('話者が替わる行の間は 0.55 秒（17 フレーム）', Math.abs(gap - 17) <= 1, `間=${gap} フレーム`);
    record('クリップの長さは wav の長さ（フレーム）', Math.abs((c0?.duration_frame ?? 0) - Math.round(l2[0].duration_seconds * fps)) <= 1,
      `クリップ=${c0?.duration_frame} wav=${l2[0].duration_seconds}s`);
    const tl = await tracks();
    const audio = tl.find((t) => t.track_id === l2[0].track_id);
    record('自動で「読み上げ」の音声トラックができる', audio?.type === 'audio' && audio?.name === '読み上げ', JSON.stringify(audio));
    const subs = (await call('subtitle_list', {})).data;
    record('字幕が 2 件、音声と同じ時刻・同じ文', subs.count === 2 && subs.subtitles.every((s, i) => s.start_frame === l2[i].start_frame && s.end_frame === l2[i].end_frame && s.text === script2.data.lines[i].text),
      JSON.stringify(subs.subtitles?.map((s) => [s.start_frame, s.end_frame, s.text])));
    record('字幕のスタイルが話者ごとに作られる', ['ずんだもん', '四国めたん'].every((n) => (subs.styles ?? []).some((s) => (s.name ?? s) === n)), JSON.stringify(subs.styles).slice(0, 200));
  }
  const after1 = await snapshot();
  record('tts_script 1 回で undo の履歴は 1 件', after1.hist === base1.hist + 1, `前=${base1.hist} 後=${after1.hist}`);
  const hist = await call('history', { limit: 1 });
  const top = (hist.data.items ?? hist.data.entries ?? [])[0];
  record('履歴の題名は「AI: 」で始まる', /AI: /.test(top?.title ?? top?.text ?? JSON.stringify(top ?? {})), JSON.stringify(top ?? {}).slice(0, 120));
  await expectOk('undo (2 行の台本が 1 回で戻る)', 'undo', {}, null);
  const undone1 = await snapshot();
  record('undo でクリップ・トラック・字幕が元に戻る', undone1.clips === base1.clips && undone1.tracks === base1.tracks && undone1.subs === base1.subs,
    `クリップ ${base1.clips}→${undone1.clips} トラック ${base1.tracks}→${undone1.tracks} 字幕 ${base1.subs}→${undone1.subs}`);

  // ---- 立ち絵の登録（試験用の単色の PNG） ----
  const imgDir = join(workDir, 'portraits');
  mkdirSync(imgDir, { recursive: true });
  const parts = { closed: '0x3FA34D', open: '0x2E7D3A', a: '0x57C26A', i: '0x6FD083', u: '0x8BDC9B', e: '0xA6E6B3', o: '0xC1F0CB', blink: '0x1F5A28' };
  const metan = { closed: '0xE0559B', open: '0xB93D7E', a: '0xEA79B2', i: '0xF098C4', u: '0xF4B3D2', e: '0xF8CCE0', o: '0xFBE0EC', blink: '0x8A2C5C' };
  const makePng = (dir, name, color) => {
    mkdirSync(dir, { recursive: true });
    const file = join(dir, `${name}.png`);
    execFileSync(ffmpeg, ['-y', '-loglevel', 'error', '-f', 'lavfi', '-i', `color=c=${color}:s=240x360:d=1`, '-frames:v', '1', file], { stdio: 'inherit' });
    return file;
  };
  const filesOf = (dir, set) => Object.fromEntries(Object.entries(set).map(([k, v]) => [k, makePng(dir, k, v)]));
  const zFiles = filesOf(join(imgDir, 'zundamon'), parts);
  const mFiles = filesOf(join(imgDir, 'metan'), metan);
  await expectError('portrait_register (closed と open が無いと BAD_ARGUMENT)', 'portrait_register', { name: 'ずんだもん', a: zFiles.a }, 'BAD_ARGUMENT');
  await expectOk('portrait_register (ずんだもん・左)', 'portrait_register', { name: 'ずんだもん', position: 'left', height_ratio: 0.4, ...zFiles }, null);
  await expectOk('portrait_register (四国めたん・右)', 'portrait_register', { name: '四国めたん', position: 'right', height_ratio: 0.4, ...mFiles }, null);

  // ---- 2 人 4 行の掛け合い（立ち絵つき） ----
  const base2 = await snapshot();
  const dialog = [
    { text: '今日はなにをするのだ？', speaker: 'ずんだもん' },
    { text: 'まずは動画の編集ですわ。', speaker: '四国めたん' },
    { text: 'それは楽しみなのだ。', speaker: 'ずんだもん' },
    { text: 'ええ、がんばりましょう。', speaker: '四国めたん' },
  ];
  const script4 = await expectOk('tts_script (2 人 4 行・立ち絵つき)', 'tts_script', { lines: dialog, subtitles: true, portraits: true }, (d) =>
    d.line_count === 4 && d.portrait?.portraits?.length === 2 ? null : JSON.stringify(d).slice(0, 400));
  const l4 = script4.data.lines ?? [];
  const pt = script4.data.portrait?.portraits ?? [];
  if (l4.length === 4 && pt.length === 2) {
    const clips = await allClips();
    const inLine = (c, line) => c.position_frame >= line.start_frame && c.position_frame + c.duration_frame <= line.end_frame;
    for (const who of ['ずんだもん', '四国めたん']) {
      const p = pt.find((x) => x.character === who);
      const mine = l4.filter((l) => l.character === who);
      const others = l4.filter((l) => l.character !== who);
      // 口パクのトラックには目パチ（blink.png）も載る。目パチは話していない側にも付くので、口パクの検査から除く
      const onMouthTrack = clips.filter((c) => c.track_id === p.mouth_track_id);
      const mouth = onMouthTrack.filter((c) => !/blink/i.test(c.name ?? ''));
      record(`${who}: 目パチのクリップ数が登録の報告と一致する`, onMouthTrack.length - mouth.length === p.blink_clips, `トラック上=${onMouthTrack.length} 口パク=${mouth.length} 目パチ=${p.blink_clips}`);
      record(`${who}: 口パクのクリップは話している行の中だけにある`, mouth.length === p.mouth_clips && mouth.every((c) => mine.some((l) => inLine(c, l))), `口パク=${mouth.length} 件 / ${p.mouth_clips}`);
      record(`${who}: 相手が話している行には口パクが無い`, mouth.every((c) => !others.some((l) => c.position_frame < l.end_frame && c.position_frame + c.duration_frame > l.start_frame)), '');
      const base = clips.find((c) => c.clip_id === p.base_clip_id);
      const list = (await call('effect_list', { clip_id: p.base_clip_id })).data.effects ?? [];
      const blend = list.find((e) => e.effect_id === 'qtblend');
      const kf = blend ? (await call('effect_keyframes', { clip_id: p.base_clip_id, index: blend.index, param: 'rect', action: 'list' })).data.keyframes ?? [] : [];
      const frames = kf.map((k) => k.frame);
      const hits = mine.filter((l) => frames.some((f) => Math.abs(f - (l.start_frame - (base?.position_frame ?? 0))) <= 2));
      record(`${who}: 各行の話し始めに跳ねのキーフレームがある`, !!blend && hits.length === mine.length && kf.length >= mine.length * 2, `行=${mine.length} 一致=${hits.length} キーフレーム=${kf.length}`);
    }
  }
  const after2 = await snapshot();
  record('立ち絵つきの台本も undo の履歴は 1 件', after2.hist === base2.hist + 1, `前=${base2.hist} 後=${after2.hist}`);
  await expectOk('undo (掛け合い・字幕・立ち絵が 1 回で戻る)', 'undo', {}, null);
  const undone2 = await snapshot();
  record('undo でクリップ・トラック・字幕が元に戻る (立ち絵つき)', undone2.clips === base2.clips && undone2.tracks === base2.tracks && undone2.subs === base2.subs,
    `クリップ ${base2.clips}→${undone2.clips} トラック ${base2.tracks}→${undone2.tracks} 字幕 ${base2.subs}→${undone2.subs}`);

  // ---- D: 話していない側を暗くする明るさのキーフレームは、最初も含めて全部離散（|=） ----
  const dimScript = await expectOk('tts_script (dim_inactive: 話していない側を暗くする)', 'tts_script', { lines: dialog, portraits: true, dim_inactive: true }, (d) =>
    d.portrait?.portraits?.length === 2 ? null : JSON.stringify(d).slice(0, 300));
  for (const p of dimScript.data.portrait?.portraits ?? []) {
    const eff = (await call('effect_list', { clip_id: p.base_clip_id })).data.effects ?? [];
    const bright = eff.find((e) => e.effect_id === 'brightness');
    const lv = bright ? (await call('effect_keyframes', { clip_id: p.base_clip_id, index: bright.index, param: 'level', action: 'list' })).data.keyframes ?? [] : [];
    record(`${p.character}: 明るさのキーフレームは全部離散（|=）`, lv.length >= 2 && lv.every((k) => k.interpolation === 'discrete'), JSON.stringify(lv).slice(0, 300));
  }
  await expectOk('undo (dim_inactive の台本)', 'undo', {}, null);

  // ---- 失敗した時は何も残さない ----
  await expectError('tts_script (立ち絵が無い話者で portraits は NOT_FOUND)', 'tts_script', { lines: [{ text: 'こんにちは', speaker: 'ずんだもん' }, { text: 'やあ', speaker: '春日部つむぎ' }], portraits: true }, 'NOT_FOUND');
  const after3 = await snapshot();
  record('失敗した台本は履歴・クリップを残さない', after3.hist === undone2.hist && after3.clips === undone2.clips && after3.tracks === undone2.tracks, JSON.stringify(after3));
}

// ---- 単体で動かす ----

async function standalone() {
  const argv = process.argv.slice(2);
  const option = (name, fallback) => {
    const i = argv.indexOf(`--${name}`);
    return i >= 0 && argv[i + 1] ? argv[i + 1] : fallback;
  };
  const port = Number(option('port', '8767'));
  const ffmpeg = option('ffmpeg', 'ffmpeg');
  const keep = argv.includes('--keep');
  const ttsMode = option('tts-env', '');
  const tokenFile = join(homedir(), '.mcp-debugbridge', 'tokens', `app-kdenlive-${port}.token`);
  const endpoint = `http://127.0.0.1:${port}/mcp`;
  if (!existsSync(tokenFile)) {
    console.error(`トークンファイルがありません: ${tokenFile}（Kdenlive を起動してください）`);
    process.exit(2);
  }
  const token = readFileSync(tokenFile, 'utf8').trim();
  let sessionId = null;
  let nextId = 1;
  const results = [];
  const record = (name, pass, detail = '') => {
    results.push({ name, pass, detail });
    console.log(`${pass ? 'PASS' : 'FAIL'}  ${name}${detail ? '  ' + detail : ''}`);
  };
  const post = async (body) => {
    const headers = { 'Content-Type': 'application/json', Accept: 'application/json, text/event-stream', Authorization: `Bearer ${token}` };
    if (sessionId) headers['Mcp-Session-Id'] = sessionId;
    const response = await fetch(endpoint, { method: 'POST', headers, body: JSON.stringify(body) });
    const text = await response.text();
    let json = null;
    try {
      json = text ? JSON.parse(text) : null;
    } catch {
      // JSON でない応答は text で見る
    }
    return { status: response.status, headers: response.headers, json, text };
  };
  const call = async (name, args = {}) => {
    const r = await post({ jsonrpc: '2.0', id: nextId++, method: 'tools/call', params: { name, arguments: args } });
    if (r.status !== 200 || !r.json || r.json.error) throw new Error(`${name}: HTTP ${r.status} ${r.text.slice(0, 300)}`);
    const result = r.json.result;
    return { isError: !!result.isError, data: result.structuredContent ?? {}, text: (result.content ?? []).map((c) => c.text ?? '').join('\n') };
  };
  const expectOk = async (label, name, args, check) => {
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
  };
  const expectError = async (label, name, args, code) => {
    try {
      const r = await call(name, args);
      const ok = r.isError && (!code || r.data.code === code);
      record(label, ok, ok ? `code=${r.data.code}` : `期待: ${code} / 実際: ${r.isError ? r.data.code : '成功してしまった'}`);
      return r;
    } catch (e) {
      record(label, false, String(e.message ?? e));
      return { isError: false, data: {}, text: '' };
    }
  };

  const init = await post({ jsonrpc: '2.0', id: nextId++, method: 'initialize', params: { protocolVersion: '2025-06-18', capabilities: {}, clientInfo: { name: 'smoke-tts', version: '1' } } });
  sessionId = init.headers.get('mcp-session-id');
  await post({ jsonrpc: '2.0', method: 'notifications/initialized' });
  record('initialize', init.status === 200 && !!sessionId, `status=${init.status}`);

  const workDir = mkdtempSync(join(tmpdir(), 'kdenlive-ai-smoke-tts-'));
  console.log(`作業フォルダ: ${workDir}`);
  const ctx = { call, expectOk, expectError, record, workDir, ffmpeg, keep, ttsMode };
  const names = ((await post({ jsonrpc: '2.0', id: nextId++, method: 'tools/list', params: {} })).json?.result?.tools ?? []).map((t) => t.name);
  const missing = ['tts_speakers', 'tts_synthesize', 'tts_script', 'tts_wait', 'tts_reading', 'portrait_register'].filter((n) => !names.includes(n));
  record('tools/list に全ツールがある', missing.length === 0, missing.length ? `無い: ${missing.join(', ')}` : `${names.length} 件`);
  await workTts(ctx);
  if (!keep) {
    await expectOk('project_save (保存してから終了)', 'project_save', {}, null).catch(() => {});
    await quitAndCheck({ expectOk, record, port });
    if (!ttsMode) await checkEngineStopped(ctx);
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

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  standalone().catch((e) => {
    console.error(e);
    process.exit(3);
  });
}
