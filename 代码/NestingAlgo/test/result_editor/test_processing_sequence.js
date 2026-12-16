const assert = require('node:assert/strict');
require('../../src/result_editor/editor_state.js');
require('../../src/result_editor/canvas_renderer.js');
require('../../src/result_editor/export_serializer.js');
const editor = globalThis.ResultEditor;

const makeSheet = (sheetId, orders) => ({
  sheetId,
  width: 200,
  height: 120,
  parts: orders.map((morderNo, i) => ({
    id: sheetId + i,
    morderNo,
    sortNumber: (sheetId === 'S1' ? 10 : 20) + i,
    processingSequence: i + 1,
    front: { x: 10 + (i % 3) * 45, y: 10 + Math.floor(i / 3) * 55, rotation: 0 },
    boundingBox: { width: 10, height: 10 },
  })),
});

const checkSheet = (sheet, expectedIds) => {
  assert.deepEqual(sheet.parts.map(p => p.id), expectedIds);
  sheet.parts.forEach((part, index) => {
    const seq = index + 1;
    assert.equal(part.seq, seq);
    assert.equal(part.raw.processingSequence, seq);
    assert.equal(sheet.raw.parts[index].processing_sequence, seq);
    for (const svg of [sheet.frontPreviewSvg, sheet.backPreviewSvg]) {
      assert.ok(svg.includes(`data-part-seq="${seq}" data-processing-seq="${seq}" data-part-id="${part.id}"`));
    }
  });
};

editor.loadResult({ sheets: [makeSheet('S1', [...'ABACB']), makeSheet('S2', [...'BAB'])] });
const first = editor.state.sheets.get('S1');
const second = editor.state.sheets.get('S2');
checkSheet(first, ['S10', 'S12', 'S11', 'S14', 'S13']);
checkSheet(second, ['S20', 'S22', 'S21']);

// Remove the first A, then place it on board two and apply from that board.
editor.deletePart('S10');
editor.setActiveSheet('S2');
assert.ok(editor.addPartToActiveSheet(editor.state.unplacedParts[0].id));
const movedId = editor.state.selectedPartId;
editor.commitChanges();
checkSheet(first, ['S11', 'S14', 'S12', 'S13']);
checkSheet(second, ['S20', 'S22', 'S21', movedId]);
assert.equal(second.parts[3].raw.sortNumber, 10);
const exported = JSON.parse(editor.exportResult(editor.state));
checkSheet(exported.sheets[0], first.parts.map(p => p.id));
checkSheet(exported.sheets[1], second.parts.map(p => p.id));

// A valid server sequence is authoritative even when local geometry is approximate.
const authoritative = makeSheet('S3', [...'BAA']);
authoritative.parts[0].front.x = 150;
editor.loadResult({ sheets: [authoritative] });
checkSheet(editor.state.sheets.get('S3'), ['S30', 'S31', 'S32']);
editor.movePart('S31', -35, 0);
checkSheet(JSON.parse(editor.exportResult(editor.state)).sheets[0], ['S31', 'S32', 'S30']);
editor.commitChanges();
checkSheet(editor.state.sheets.get('S3'), ['S31', 'S32', 'S30']);

// Two returned instances can share one pool row while keeping separate instance numbers.
const returns = makeSheet('S1', ['A', 'A']);
returns.parts.forEach(part => { part.contourId = 'shared'; });
editor.loadResult({ sheets: [returns, makeSheet('S2', [])] });
editor.deletePart('S10');
editor.deletePart('S11');
editor.setActiveSheet('S2');
assert.equal(editor.state.unplacedParts.length, 1);
assert.ok(editor.addPartToActiveSheet());
assert.ok(editor.addPartToActiveSheet());
assert.deepEqual(editor.state.parts.map(p => p.raw.sortNumber).sort(), [10, 11]);
