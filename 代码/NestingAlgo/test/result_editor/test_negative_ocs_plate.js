const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const sandbox = { console };
vm.createContext(sandbox);
for (const file of ['editor_state.js', 'canvas_renderer.js']) {
  vm.runInContext(fs.readFileSync(path.join(__dirname, '../../src/result_editor', file), 'utf8'), sandbox);
}
const editor = sandbox.ResultEditor;
const geometry = JSON.parse(fs.readFileSync(process.argv[2], 'utf8'));
const near = (a, b) => assert.ok(Math.abs(a - b) < 1e-6, `${a} != ${b}`);

for (const rotation of [0, 90, -90, 180]) {
  editor.loadResult({
    board: { width: 1000, height: 1000 },
    contours: [{ contour_id: 'plate', boundingBox: { width: 300, height: 80 }, geometry }],
    sheets: [{ sheetId: 'sheet', width: 1000, height: 1000,
      parts: [{ id: 'part', contour_id: 'plate', front: { x: 400, y: 400, rotation } }], unplacedParts: [] }],
  });
  const resolved = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
  assert.equal(resolved.renderMode, 'fill');
  assert.equal(resolved.outers.length, 1);
  assert.equal(resolved.holes.length, 6);
  assert.equal(resolved.paths.length, 7, 'boundary entities must not reappear as helper paths');
  near(resolved.bounds.width, rotation % 180 === 0 ? 300 : 80);
  near(resolved.bounds.height, rotation % 180 === 0 ? 80 : 300);
  const angle = rotation * Math.PI / 180;
  const source = geometry.topology.r[0].primitives[0][2];
  // Source datum is (-150,-40); every ring uses that same datum and pose.
  near(resolved.outer[0].x, 400 + (source[0] + 150) * Math.cos(angle) - (source[1] + 40) * Math.sin(angle));
  near(resolved.outer[0].y, 400 + (source[0] + 150) * Math.sin(angle) + (source[1] + 40) * Math.cos(angle));
  assert.ok(resolved.paths.every(p => p.points.every(q => Number.isFinite(q.x) && Number.isFinite(q.y))));
  const svg = editor.buildSheetPreviewSvg(editor.state, editor.state.sheets.get(editor.state.activeSheetId), 'front');
  assert.ok(svg.includes('fill-rule="evenodd"'), 'preview must cut holes out of the part fill');
}
console.log('PASS: negative OCS plate editor fill, six holes, full dimensions and rotations');
