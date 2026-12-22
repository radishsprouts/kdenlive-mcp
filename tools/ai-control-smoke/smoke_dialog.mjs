// ツールの処理中に、本体が人に確かめるダイアログを開いて返らなくならないことの試験（smoke.mjs から呼ぶ）。
// 音声トラックが足りない時の試験は smoke_playback.mjs の素材の配置で行う。
export async function workDialog({ call, expectOk, record, media }) {
  console.log('\n--- 無人の時のダイアログ ---');
  await expectOk('project_new (30 fps。コピー元)', 'project_new', { width: 1280, height: 720, fps: 30, force: true }, null);
  const imported = await expectOk('media_import (コピー元の素材)', 'media_import', { paths: [media.video] }, null);
  const binId = (imported.data.clips ?? imported.data.imported ?? [])[0]?.bin_id;
  const source = await expectOk('track_add (コピー元)', 'track_add', { type: 'video', name: 'コピー元' }, null);
  const clip = await expectOk('timeline_insert (コピー元)', 'timeline_insert', { bin_id: binId, track_id: source.data.track_id, position: 0, mode: 'video' }, null);
  await expectOk('timeline_copy', 'timeline_copy', { clip_ids: [clip.data.clip_id] }, null);
  await expectOk('project_new (25 fps。貼り付け先)', 'project_new', { width: 1280, height: 720, fps: 25, force: true }, null);
  const target = await expectOk('track_add (貼り付け先)', 'track_add', { type: 'video', name: '貼り付け先' }, null);
  const pasted = await Promise.race([
    call('timeline_paste', { track_id: target.data.track_id, position: 0 }),
    new Promise((r) => setTimeout(() => r(null), 20000)),
  ]);
  const dialog = (await call('kdenlive_status')).data.dialog;
  record('fps の違うプロジェクトからの貼り付けは、ダイアログを出さずに返る', pasted?.isError === true && /30 fps.*25 fps/.test(pasted.text) && dialog?.open !== true,
    pasted ? `${pasted.isError ? 'エラー' : '成功'}: ${pasted.text.slice(0, 160)}` : `20 秒返らない dialog=${JSON.stringify(dialog)}`);
}
