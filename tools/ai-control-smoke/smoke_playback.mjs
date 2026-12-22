// 再生中にトラック・ミックスの構成を変えても落ちないことの試験（smoke.mjs から呼ぶ）。
// 描画のスレッドが使っている最中のトラックを付け外しすると、MLT の中で落ちていた（track_move で 2 回）。
const ROUNDS = 12;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

export async function workPlayback({ call, expectOk, record, media }) {
  console.log('\n--- 再生中の編集 ---');
  await expectOk('project_new (再生中の編集)', 'project_new', { width: 1280, height: 720, fps: 30, force: true }, null);
  const imported = await expectOk('media_import (再生中の編集の素材)', 'media_import', { paths: [media.video] }, null);
  const binId = (imported.data.clips ?? imported.data.imported ?? [])[0]?.bin_id;
  const lanes = [];
  for (const name of ['再生1', '再生2', '再生3']) {
    const t = await expectOk(`track_add (${name})`, 'track_add', { type: 'video', name }, null);
    lanes.push(t.data.track_id);
  }
  let firstClip = null;
  const created = [];
  for (const track_id of lanes) {
    for (let i = 0; i < 3; i += 1) {
      const r = await call('timeline_insert', { bin_id: binId, track_id, position: i * 2, in: 1, out: 3 });
      if (r.isError) {
        record('timeline_insert (再生中の編集の素材)', false, r.text.slice(0, 200));
        return;
      }
      created.push(...(r.data.created_audio_tracks ?? []));
      firstClip ??= r.data.clip_id ?? r.data.clips?.[0]?.clip_id;
    }
  }

  // 対になる音声トラックが無い時、本体は「作るか」のダイアログを開いて返事を待ち、呼び出しが返らなかった
  const tracks = (await call('track_list')).data.tracks ?? [];
  const createdAudio = created.filter((id) => tracks.some((t) => t.track_id === id && t.type === 'audio'));
  record('timeline_insert は足りない音声トラックを作って返す（ダイアログを出さない）', created.length > 0 && createdAudio.length === created.length,
    `作った=${JSON.stringify(created)} 音声=${JSON.stringify(createdAudio)}`);

  const play = () => call('monitor_play', { play: true, position: 0 });
  /** 再生しながら step を繰り返す。1 回でも失敗・切断したら、その回と文を返す */
  const whilePlaying = async (label, step) => {
    let problem = null;
    try {
      await play();
      await sleep(300);
      for (let i = 0; i < ROUNDS && !problem; i += 1) {
        const r = await step(i);
        if (r.isError) problem = `${i + 1} 回目: ${r.text.slice(0, 200)}`;
        await sleep(40);
      }
      const now = await call('monitor_play', { play: true });
      if (!problem && now.data.playing !== true) problem = '再生が続いていない';
      const a = now.data.position_frame;
      await sleep(500);
      const b = (await call('monitor_play', { play: true })).data.position_frame;
      if (!problem && a === b) problem = `再生の位置が進まない（${a}）`;
    } catch (e) {
      problem = `接続が切れた（落ちた疑い）: ${e.message ?? e}`;
    }
    record(label, !problem, problem ?? `${ROUNDS} 回`);
    return !problem;
  };

  const ok = (await whilePlaying('再生中の track_move を繰り返しても落ちず、再生が続く', (i) =>
      call('track_move', { track_id: lanes[1], direction: i % 2 ? 'up' : 'down' })))
    && (await whilePlaying('再生中の undo / redo（track_move）でも落ちない', (i) => call(i % 2 ? 'redo' : 'undo')))
    && (await whilePlaying('再生中の track_add / undo でも落ちない', (i) => (i % 2 ? call('undo') : call('track_add', { type: 'video', name: '追加' }))))
    && (await whilePlaying('再生中の track_delete / undo でも落ちない', (i) => (i % 2 ? call('undo') : call('track_delete', { track_id: lanes[2], force: true }))))
    && (await whilePlaying('再生中のミックスの追加・変更・削除でも落ちない', (i) => [
      () => call('transition_add', { kind: 'mix', clip_id: firstClip, side: 'end', duration: 0.25 }),
      () => call('mix_set', { clip_id: firstClip, duration: 0.2, alignment: 'center' }),
      () => call('mix_remove', { clip_id: firstClip }),
    ][i % 3]()))
    && (await whilePlaying('再生中の effect_add / effect_remove でも落ちない', (i) =>
      call(i % 2 ? 'effect_remove' : 'effect_add', i % 2 ? { clip_id: firstClip, index: 0 } : { clip_id: firstClip, effect_id: 'brightness' })))
    && (await whilePlaying('再生中のエフェクトの undo / redo でも落ちない', (i) => call(i % 2 ? 'redo' : 'undo')));
  if (ok) {
    await expectOk('monitor_play (再生中の編集の後に止められる)', 'monitor_play', { play: false }, (d) => (d.playing === false ? null : JSON.stringify(d)));
    await expectOk('frame_preview (再生中の編集の後も描画できる)', 'frame_preview', { position: 1 }, null);
  }
}
