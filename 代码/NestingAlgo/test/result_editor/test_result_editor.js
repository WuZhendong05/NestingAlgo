const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');

const root = path.resolve(__dirname, '../..');
const listeners = new Map();
const contextCalls = [];

const sandbox = {
  console,
  JSON,
  Math,
  document: {
    getElementById(id) {
      if (id !== 'editorCanvas') {
        return null;
      }
      return sandbox.canvas;
    },
  },
  addEventListener(type, handler) {
    listeners.set(type, handler);
  },
  ResultEditor: undefined,
};
sandbox.globalThis = sandbox;

sandbox.canvas = {
  width: 640,
  height: 480,
  getContext() {
    return {
      save: () => contextCalls.push(['save']),
      restore: () => contextCalls.push(['restore']),
      beginPath: () => contextCalls.push(['beginPath']),
      moveTo: (...args) => contextCalls.push(['moveTo', ...args]),
      lineTo: (...args) => contextCalls.push(['lineTo', ...args]),
      closePath: () => contextCalls.push(['closePath']),
      fill: (...args) => contextCalls.push(['fill', ...args]),
      stroke: (...args) => contextCalls.push(['stroke', ...args]),
      setLineDash: (...args) => contextCalls.push(['setLineDash', ...args]),
      clearRect: (...args) => contextCalls.push(['clearRect', ...args]),
      fillRect: (...args) => contextCalls.push(['fillRect', ...args]),
      strokeRect: (...args) => contextCalls.push(['strokeRect', ...args]),
      fillText: (...args) => contextCalls.push(['fillText', ...args]),
      set fillStyle(value) { contextCalls.push(['fillStyle', value]); },
      set strokeStyle(value) { contextCalls.push(['strokeStyle', value]); },
      set lineWidth(value) { contextCalls.push(['lineWidth', value]); },
      set lineJoin(value) { contextCalls.push(['lineJoin', value]); },
      set lineCap(value) { contextCalls.push(['lineCap', value]); },
      set font(value) { contextCalls.push(['font', value]); },
    };
  },
  addEventListener(type, handler) {
    listeners.set(`canvas:${type}`, handler);
  },
};

for (const script of [
  'src/result_editor/editor_state.js',
  'src/result_editor/canvas_renderer.js',
  'src/result_editor/interaction_controller.js',
  'src/result_editor/export_serializer.js',
]) {
  vm.runInNewContext(fs.readFileSync(path.join(root, script), 'utf8'), sandbox, { filename: script });
}

const editor = sandbox.ResultEditor;
assert.ok(editor, 'ResultEditor namespace should exist');
assert.equal(typeof editor.loadResult, 'function');
assert.equal(typeof editor.setupInteractions, 'function');
assert.equal(typeof editor.render, 'function');
assert.equal(typeof editor.exportResult, 'function');
assert.equal(typeof editor.importResult, 'function');

const rotatedBoundsFromDatum = (width, height, rotation, anchorX, anchorY) => {
  const radian = rotation * Math.PI / 180;
  const cosine = Math.cos(radian);
  const sine = Math.sin(radian);
  const corners = [
    { x: 0, y: 0 },
    { x: width, y: 0 },
    { x: width, y: height },
    { x: 0, y: height },
  ].map((point) => ({
    x: point.x * cosine - point.y * sine + anchorX,
    y: point.x * sine + point.y * cosine + anchorY,
  }));
  const xs = corners.map((point) => point.x);
  const ys = corners.map((point) => point.y);
  return {
    minX: Math.min(...xs),
    minY: Math.min(...ys),
    maxX: Math.max(...xs),
    maxY: Math.max(...ys),
  };
};

const approxEqual = (actual, expected, tolerance = 0.001) => Math.abs(actual - expected) <= tolerance;

editor.loadResult({
  board: { width: 100, height: 80 },
  parts: [{ id: 'p1', x: 5, y: 6, width: 10, height: 12, selected: false }],
  unplacedParts: [{ id: 'u1' }],
});

assert.equal(editor.state.interactionMode, 'preview');
assert.equal(editor.state.parts.length, 1);
assert.equal(editor.movePart('p1', 3, 4), true);
assert.equal(editor.state.parts[0].x, 8);
assert.equal(editor.rotatePart('p1'), true);
assert.equal(editor.state.parts[0].width, 12);
assert.equal(editor.deletePart('p1'), true);
assert.equal(editor.state.unplacedParts.length, 2);
assert.equal(editor.undo(), true);

editor.loadResult({
  board: { width: 100, height: 80 },
  parts: [{ id: 'rot', x: 10, y: 10, width: 10, height: 20, selected: false }],
  unplacedParts: [],
});
assert.equal(editor.setPartRotation('rot', 45), true);
assert.ok(editor.state.parts[0].width > 20);
assert.ok(editor.state.parts[0].height > 20);
assert.equal(editor.movePart('rot', 200, 200), true);
const rotatedClampBounds = rotatedBoundsFromDatum(10, 20, 45, editor.state.parts[0].x, editor.state.parts[0].y);
assert.ok(rotatedClampBounds.minX >= -0.001);
assert.ok(rotatedClampBounds.minY >= -0.001);
assert.ok(rotatedClampBounds.maxX <= 100.001);
assert.ok(rotatedClampBounds.maxY <= 80.001);

editor.loadResult({
  board: { width: 100, height: 80 },
  contours: [
    {
      contour_id: 'c-fit',
      boundingBox: { width: 30, height: 12 },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-contour-box',
      width: 100,
      height: 80,
      parts: [
        {
          id: 'uses-contour-box',
          contour_id: 'c-fit',
          front: { x: 10, y: 10, rotation: 0 },
        },
      ],
    },
  ],
  unplacedParts: [],
});
assert.equal(editor.state.parts[0].width, 30);
assert.equal(editor.state.parts[0].height, 12);
assert.equal(editor.movePart('uses-contour-box', 200, 200), true);
assert.equal(editor.state.parts[0].x, 70);
assert.equal(editor.state.parts[0].y, 68);

editor.loadResult({
  board: { width: 200, height: 120 },
  parts: [{ id: 'drag', x: 20, y: 30, width: 20, height: 10, selected: false }],
  unplacedParts: [],
});
assert.equal(editor.setInteractionMode('edit'), true);
editor.setupInteractions(sandbox.canvas);
const dragViewport = editor.state.viewport;
listeners.get('canvas:mousedown')({
  offsetX: dragViewport.offsetX + 25 * dragViewport.zoom,
  offsetY: dragViewport.offsetY + (120 - 35) * dragViewport.zoom,
});
listeners.get('canvas:mousemove')({
  offsetX: dragViewport.offsetX + 40 * dragViewport.zoom,
  offsetY: dragViewport.offsetY + (120 - 45) * dragViewport.zoom,
});
listeners.get('canvas:mouseup')();
assert.equal(editor.state.selectedPartId, 'drag');
assert.equal(editor.state.parts[0].x, 35);
assert.equal(editor.state.parts[0].y, 40);
assert.equal(typeof listeners.get('keydown'), 'function');

listeners.get('keydown')({ key: 'r' });
assert.equal(editor.state.parts[0].rotation, 90);
listeners.get('keydown')({ key: 'Delete' });
assert.equal(editor.state.parts.length, 0);
assert.equal(editor.state.unplacedParts.length, 1);

const renderInfo = editor.render(editor.state, sandbox.canvas);
assert.equal(renderInfo.parts, editor.state.parts.length);
assert.ok(contextCalls.some(([name]) => name === 'clearRect'));
assert.ok(!contextCalls.some(([name, value]) => name === 'fillText' && value === 'drag'), 'canvas render should not paint deleted-part debug labels');

editor.loadResult({
  sheets: [
    {
      sheetId: 'PB2605250001',
      sizeType: 'S1',
      width: 120,
      height: 90,
      thickness: 14,
      frontPreviewSvg: '<svg id="server-side-preview-front"></svg>',
      backPreviewSvg: '<svg id="server-side-preview-back"></svg>',
      parts: [],
    },
  ],
  unplacedParts: [],
});
assert.equal(editor.state.sheetTemplates[0].type, 'S1');
assert.match(editor.state.sheets.get('PB2605250001').frontPreviewSvg, /^<svg[\s>]/);
assert.match(editor.state.sheets.get('PB2605250001').backPreviewSvg, /^<svg[\s>]/);
assert.doesNotMatch(editor.state.sheets.get('PB2605250001').frontPreviewSvg, /server-side-preview-front/);
assert.doesNotMatch(editor.state.sheets.get('PB2605250001').backPreviewSvg, /server-side-preview-back/);
assert.equal(editor.state.sheets.get('PB2605250001').raw.frontPreviewSvg, undefined);
assert.equal(editor.state.sheets.get('PB2605250001').raw.backPreviewSvg, undefined);

editor.loadResult({
  sheets: [
    {
      sheetId: 'sheet-400-500-18',
      sheetNo: 'sheet-400-500-18',
      sizeType: '400*500*18',
      length: 400,
      width: 500,
      height: 18,
      utilization: 0.873,
      packageUtilizationRate: 0.92,
      materialCode: 'Q235',
      parts: [
        {
          id: 'business-part',
          morderNo: 'MO-240601-001',
          sortNumber: 2,
          processingSequence: 7,
          contourId: 'biz-contour',
          front: { x: 10, y: 12, rotation: 0 },
          boundingBox: { width: 10, height: 8 },
        },
      ],
    },
  ],
  contours: [
    {
      contourId: 'biz-contour',
      boundingBox: { width: 10, height: 8 },
      outerContour: [
        { x: 0, y: 0 },
        { x: 10, y: 0 },
        { x: 10, y: 8 },
        { x: 0, y: 8 },
      ],
    },
  ],
  unplacedParts: [
    { morderNo: 'MO-240601-999', contourId: 'biz-contour', materialSpecification: 'M-999' },
  ],
});
assert.equal(editor.state.sheets.get('sheet-400-500-18').width, 400);
assert.equal(editor.state.sheets.get('sheet-400-500-18').height, 500);
assert.equal(editor.state.sheets.get('sheet-400-500-18').thickness, 18);
assert.equal(editor.state.sheets.get('sheet-400-500-18').utilization, 0.873);
assert.equal(editor.state.sheets.get('sheet-400-500-18').packageUtilizationRate, 0.92);
assert.equal(editor.state.parts[0].morderNo, 'MO-240601-001');
assert.equal(editor.state.failurePool.size, 1);

editor.loadResult({
  sheets: [
    {
      sheetId: 'PB260525200000002',
      sheetNo: 'PB260525200000002',
      sizeType: 'S2',
      width: 120,
      height: 90,
      thickness: 14,
      parts: [],
    },
    {
      sheetId: 'PB260525100000001',
      sheetNo: 'PB260525100000001',
      sizeType: 'S1',
      width: 120,
      height: 90,
      thickness: 14,
      parts: [],
    },
  ],
  unplacedParts: [],
});
assert.deepStrictEqual(Array.from(editor.state.sheets.values()).map((sheet) => sheet.sheetNo), [
  'PB260525100000001',
  'PB260525200000002',
]);
assert.equal(editor.state.activeSheetId, 'PB260525100000001');

editor.loadResult({
  sheetTemplates: [
    { type: 'S1', width: 120, height: 90, thickness: 14, material: 'Q235', marginTop: 10, marginBottom: 10, marginLeft: 8, marginRight: 8, partGap: 11 },
    { type: 'S2', width: 500, height: 300, thickness: 11, material: 'Q235', marginTop: 20, marginBottom: 20, marginLeft: 3, marginRight: 3, partGap: 11 },
  ],
  result: {
    sheets: [
      {
        sheetId: 'PB2605250002',
        sizeType: 'S1',
        width: 120,
        height: 90,
        thickness: 14,
        parts: [],
      },
    ],
    unplacedParts: [],
  },
});
assert.equal(editor.state.sheetTemplates.length, 2);
assert.equal(editor.state.sheetTemplates[0].type, 'S1');
assert.equal(editor.state.sheetTemplates[1].type, 'S2');

editor.loadResult({
  sheets: [
    {
      sheetId: 'sheet-preview-seq',
      width: 120,
      height: 90,
      parts: [
        {
          id: 'preview-seq-part',
          processing_sequence: 7,
          sortnumber: 2,
          front: { x: 16, y: 18, rotation: 0 },
          boundingBox: { width: 24, height: 14 },
        },
      ],
    },
  ],
  unplacedParts: [],
});
assert.match(editor.state.sheets.get('sheet-preview-seq').frontPreviewSvg, /data-part-seq="1"/);
assert.match(editor.state.sheets.get('sheet-preview-seq').frontPreviewSvg, /data-processing-seq="1"/);
assert.match(editor.state.sheets.get('sheet-preview-seq').frontPreviewSvg, />1<\/text>/);
assert.doesNotMatch(editor.state.sheets.get('sheet-preview-seq').frontPreviewSvg, />7<\/text>/);
assert.doesNotMatch(editor.state.sheets.get('sheet-preview-seq').frontPreviewSvg, />2<\/text>/);
assert.match(editor.state.sheets.get('sheet-preview-seq').frontPreviewSvg, /fill="#2958df"/);
assert.doesNotMatch(editor.state.sheets.get('sheet-preview-seq').frontPreviewSvg, /fill-opacity=/);
assert.match(editor.state.sheets.get('sheet-preview-seq').frontPreviewSvg, /font-size="6\.500"/);

editor.loadResult({
  sheets: [
    {
      sheetId: 'sheet-preview-grid-order',
      width: 120,
      height: 90,
      parts: [
        {
          id: 'grid-bl',
          morder_no: 'BL',
          processing_sequence: 40,
          sortNumber: 101,
          sortnumber: 101,
          front: { x: 8, y: 8, rotation: 0 },
          boundingBox: { width: 16, height: 10 },
        },
        {
          id: 'grid-br',
          morder_no: 'BR',
          processing_sequence: 30,
          sortNumber: 102,
          front: { x: 34, y: 8, rotation: 0 },
          boundingBox: { width: 16, height: 10 },
        },
        {
          id: 'grid-tl',
          morder_no: 'TL',
          processing_sequence: 20,
          sortNumber: 201,
          front: { x: 8, y: 34, rotation: 0 },
          boundingBox: { width: 16, height: 10 },
        },
        {
          id: 'grid-tr',
          morder_no: 'TR',
          processing_sequence: 10,
          sortNumber: 202,
          front: { x: 34, y: 34, rotation: 0 },
          boundingBox: { width: 16, height: 10 },
        },
      ],
    },
  ],
  unplacedParts: [],
});
const previewGridSvg = editor.state.sheets.get('sheet-preview-grid-order').frontPreviewSvg;
assert.match(previewGridSvg, /data-part-seq="1" data-processing-seq="1" data-part-id="grid-bl" data-morder="BL"/);
assert.match(previewGridSvg, /data-part-seq="2" data-processing-seq="2" data-part-id="grid-br" data-morder="BR"/);
assert.match(previewGridSvg, /data-part-seq="3" data-processing-seq="3" data-part-id="grid-tl" data-morder="TL"/);
assert.match(previewGridSvg, /data-part-seq="4" data-processing-seq="4" data-part-id="grid-tr" data-morder="TR"/);

/*-- AC6: 验证反面 SVG 的 data-part-seq 与正面一致（正反面标签序号一致性） --*/
const previewGridBackSvg = editor.state.sheets.get('sheet-preview-grid-order').backPreviewSvg;
const extractSeq = (svg, partId) => {
  const match = svg.match(new RegExp('data-part-seq="(\\d+)"[^>]*data-part-id="' + partId + '"'));
  return match ? Number(match[1]) : -1;
};
assert.equal(extractSeq(previewGridBackSvg, 'grid-bl'), 1, 'back grid-bl seq should match front seq 1');
assert.equal(extractSeq(previewGridBackSvg, 'grid-br'), 2, 'back grid-br seq should match front seq 2');
assert.equal(extractSeq(previewGridBackSvg, 'grid-tl'), 3, 'back grid-tl seq should match front seq 3');
assert.equal(extractSeq(previewGridBackSvg, 'grid-tr'), 4, 'back grid-tr seq should match front seq 4');

/*-- AC6: verify processingSequence writes displaySequence while sortNumber is preserved --*/
const gridSheet = editor.state.sheets.get('sheet-preview-grid-order');
const gridParts = gridSheet.parts;
const partByMorder = (morder) => gridParts.find((p) => (p.morderNo || p.raw?.morder_no) === morder);
assert.equal(partByMorder('BL').raw.processingSequence, 1, 'BL processingSequence writeback');
assert.equal(partByMorder('BL').raw.processing_sequence, 1, 'BL processing_sequence writeback');
assert.equal(partByMorder('BL').raw.sortNumber, 101, 'BL sortNumber should be preserved');
assert.equal(partByMorder('BL').raw.sortnumber, 101, 'BL sortnumber should be preserved');
assert.equal(partByMorder('BR').raw.processingSequence, 2, 'BR processingSequence writeback');
assert.equal(partByMorder('BR').raw.sortNumber, 102, 'BR sortNumber should be preserved');
assert.equal(partByMorder('TL').raw.processingSequence, 3, 'TL processingSequence writeback');
assert.equal(partByMorder('TL').raw.sortNumber, 201, 'TL sortNumber should be preserved');
assert.equal(partByMorder('TR').raw.processingSequence, 4, 'TR processingSequence writeback');
assert.equal(partByMorder('TR').raw.sortNumber, 202, 'TR sortNumber should be preserved');

editor.loadResult({
  sheets: [
    {
      sheetId: 'sheet-switch-a',
      width: 120,
      height: 90,
      parts: [
        {
          id: 'switch-a-part',
          front: { x: 10, y: 10, rotation: 0 },
          boundingBox: { width: 20, height: 12 },
        },
      ],
    },
    {
      sheetId: 'sheet-switch-b',
      width: 120,
      height: 90,
      parts: [
        {
          id: 'switch-b-part',
          front: { x: 26, y: 24, rotation: 0 },
          boundingBox: { width: 18, height: 10 },
        },
      ],
    },
  ],
  unplacedParts: [],
});
assert.equal(editor.setInteractionMode('edit'), true);
assert.equal(editor.setActiveSheet('sheet-switch-b'), true);
assert.equal(editor.state.activeSheetId, 'sheet-switch-b');
assert.equal(editor.state.interactionMode, 'preview');

editor.loadResult({
  sheets: [
    {
      sheetId: 'sheet-mode-toggle-no-commit',
      width: 120,
      height: 90,
      parts: [
        {
          id: 'mode-toggle-part',
          front: { x: 10, y: 10, rotation: 0 },
          boundingBox: { width: 20, height: 12 },
        },
      ],
    },
  ],
  unplacedParts: [],
});
const modeToggleSheetBefore = editor.state.sheets.get('sheet-mode-toggle-no-commit');
const previewSvgBeforeToggle = modeToggleSheetBefore.frontPreviewSvg;
const partXBeforeToggle = modeToggleSheetBefore.parts[0].x;
assert.equal(editor.setInteractionMode('edit'), true);
assert.equal(editor.movePart('mode-toggle-part', 14, 8), true);
assert.equal(editor.setInteractionMode('preview'), true);
const modeToggleSheetAfter = editor.state.sheets.get('sheet-mode-toggle-no-commit');
assert.equal(modeToggleSheetAfter.frontPreviewSvg, previewSvgBeforeToggle);
assert.equal(modeToggleSheetAfter.raw.frontPreviewSvg, undefined);
assert.notEqual(modeToggleSheetAfter.parts[0].x, partXBeforeToggle);

editor.loadResult({
  sheets: [
    {
      sheetId: 'sheet-apply-preview',
      width: 120,
      height: 90,
      parts: [
        {
          id: 'apply-preview-part',
          processing_sequence: 3,
          front: { x: 12, y: 16, rotation: 0 },
          boundingBox: { width: 24, height: 14 },
        },
      ],
    },
  ],
  unplacedParts: [],
});
const applySheetBefore = editor.state.sheets.get('sheet-apply-preview');
const previewSvgBeforeApply = applySheetBefore.frontPreviewSvg;
assert.equal(editor.movePart('apply-preview-part', 14, 8), true);
assert.equal(editor.commitChanges(), true);
const applySheetAfter = editor.state.sheets.get('sheet-apply-preview');
assert.equal(applySheetAfter.status, '已经完成');
assert.notEqual(applySheetAfter.frontPreviewSvg, previewSvgBeforeApply);
assert.equal(applySheetAfter.raw.frontPreviewSvg, undefined);
assert.equal(applySheetAfter.raw.backPreviewSvg, undefined);

editor.loadResult({
  sheets: [
    {
      sheetId: 'sheet-margin',
      width: 100,
      height: 80,
      marginTop: 10,
      marginBottom: 5,
      marginLeft: 7,
      marginRight: 9,
      parts: [
        { id: 'limit', front: { x: 20, y: 20, rotation: 0 }, boundingBox: { width: 15, height: 12 } },
      ],
    },
  ],
  unplacedParts: [
    { id: 'oversize', boundingBox: { width: 90, height: 70 } },
    { id: 'fits', boundingBox: { width: 12, height: 10 } },
  ],
});

assert.equal(editor.movePart('limit', -100, -100), true);
assert.equal(editor.state.parts[0].x, 7);
assert.equal(editor.state.parts[0].y, 5);
assert.equal(editor.movePart('limit', 200, 200), true);
assert.equal(editor.state.parts[0].x, 76);
assert.equal(editor.state.parts[0].y, 58);
assert.equal(editor.addPartToActiveSheet('oversize'), false);
assert.equal(editor.state.parts.length, 1);
assert.equal(editor.state.lastActionFeedback?.reason, 'too_large');
assert.match(String(editor.state.lastActionFeedback?.message || ''), /超过可用区|无法添加/);
assert.equal(editor.state.unplacedParts.find((part) => part.id === 'oversize')?.quantity, 1);
assert.equal(editor.addPartToActiveSheet('fits'), true);
assert.equal(editor.state.parts.length, 2);
assert.ok(editor.state.parts[1].x >= 7 && editor.state.parts[1].x + editor.state.parts[1].width <= 91);
assert.ok(editor.state.parts[1].y >= 5 && editor.state.parts[1].y + editor.state.parts[1].height <= 70);
assert.equal(editor.state.unplacedParts.some((part) => part.id === 'fits'), false);

/*-- unplaced quantity: load, multi-add decrement, delete merge --*/
editor.loadResult({
  sheets: [
    {
      sheetId: 'sheet-qty',
      width: 200,
      height: 160,
      marginTop: 0,
      marginBottom: 0,
      marginLeft: 0,
      marginRight: 0,
      parts: [],
    },
  ],
  unplacedParts: [
    {
      morderNo: 'MO-QTY',
      contourId: 'c-qty',
      quantity: 3,
      boundingBox: { width: 20, height: 15 },
    },
  ],
  contours: [
    {
      contourId: 'c-qty',
      boundingBox: { width: 20, height: 15 },
    },
  ],
});
assert.equal(editor.state.unplacedParts.length, 1);
assert.equal(editor.state.unplacedParts[0].quantity, 3);
assert.equal(editor.getUnplacedInstanceTotal(), 3);
assert.equal(editor.addPartToActiveSheet(), true);
assert.equal(editor.state.parts.length, 1);
assert.equal(editor.state.unplacedParts[0].quantity, 2);
assert.equal(editor.getUnplacedInstanceTotal(), 2);
assert.equal(editor.addPartToActiveSheet(), true);
assert.equal(editor.addPartToActiveSheet(), true);
assert.equal(editor.state.parts.length, 3);
assert.equal(editor.state.unplacedParts.length, 0);
assert.equal(editor.getUnplacedInstanceTotal(), 0);
const firstPlacedId = editor.state.parts[0].id;
assert.equal(editor.deletePart(firstPlacedId), true);
assert.equal(editor.state.unplacedParts.length, 1);
assert.equal(editor.state.unplacedParts[0].quantity, 1);
assert.equal(editor.deletePart(editor.state.parts[0].id), true);
assert.equal(editor.state.unplacedParts.length, 1);
assert.equal(editor.state.unplacedParts[0].quantity, 2);
assert.equal(editor.getUnplacedInstanceTotal(), 2);

contextCalls.length = 0;
editor.render(editor.state, sandbox.canvas);
assert.ok(contextCalls.some(([name]) => name === 'fillRect'), 'sheet render should draw the board and usable area');
assert.ok(contextCalls.some(([name]) => name === 'strokeRect'), 'sheet render should outline the board or usable area');
assert.ok(contextCalls.some(([name]) => name === 'moveTo'), 'sheet render should draw board grid lines');
assert.ok(contextCalls.some(([name]) => name === 'lineTo'), 'sheet render should draw board grid lines');

contextCalls.length = 0;
editor.loadResult({
  board: { width: 100, height: 80 },
  contours: [
    {
      contour_id: '7',
      geometry: {
        v: 1,
        q: 0,
        qa: 0,
        r: [
          [0, [
            ['P', 1, [0, 0, 10, 0, 10, 8, 0, 8]],
          ]],
        ],
      },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-1',
      width: 100,
      height: 80,
      parts: [
        {
          id: 'geom',
          contour_id: 7,
          front: { x: 20, y: 30, rotation: 0 },
          boundingBox: { width: 10, height: 8 },
          selected: false,
        },
      ],
      unplacedParts: [],
    },
  ],
});

const contourGeometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
assert.ok(contourGeometry, 'contour geometry should resolve even when part/contour ids use different primitive types');
assert.deepStrictEqual({ ...contourGeometry.bounds }, { minX: 20, minY: 30, maxX: 30, maxY: 38, width: 10, height: 8 });

editor.loadResult({
  sheets: [
    {
      sheetId: 'sheet-back',
      width: 100,
      height: 80,
      parts: [
        {
          id: 'back-pose',
          contour_id: 'back-box',
          front: { x: 10, y: 12, rotation: 90 },
          back: { x: 14, y: 44, rotation: 270 },
          boundingBox: { width: 8, height: 20 },
        },
      ],
    },
  ],
  contours: [
    {
      contour_id: 'back-box',
      boundingBox: { width: 8, height: 20 },
      outerContour: [
        { x: 0, y: 0 },
        { x: 8, y: 0 },
        { x: 8, y: 20 },
        { x: 0, y: 20 },
      ],
    },
  ],
  unplacedParts: [],
});
assert.equal(editor.setViewSide('back'), true);
assert.equal(editor.state.viewSide, 'back');
assert.equal(editor.state.parts[0].x, 14);
assert.equal(editor.state.parts[0].y, 44);
assert.equal(editor.state.parts[0].rotation, -90);
const backGeometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
assert.ok(approxEqual(backGeometry.bounds.minX, 14));
assert.ok(approxEqual(backGeometry.bounds.minY, 36));
assert.ok(approxEqual(backGeometry.bounds.maxX, 34));
assert.ok(approxEqual(backGeometry.bounds.maxY, 44));
assert.ok(approxEqual(backGeometry.bounds.width, 20));
assert.ok(approxEqual(backGeometry.bounds.height, 8));
assert.equal(editor.movePart('back-pose', 5, 3), true);

editor.loadResult({
  sheets: [{
    sheetId: 'sheet-negative-180',
    width: 100,
    height: 80,
    parts: [{
      id: 'negative-180',
      front: { x: 10, y: 12, rotation: 180 },
      back: { x: 10, y: 68, rotation: -180 },
      boundingBox: { width: 8, height: 20 },
    }],
  }],
  unplacedParts: [],
});
assert.equal(editor.setViewSide('back'), true);
assert.equal(editor.state.parts[0].rotation, -180);
assert.equal(editor.state.parts[0].raw.back.x, 19);
assert.equal(editor.state.parts[0].raw.back.y, 47);
assert.equal(editor.state.parts[0].raw.front.x, 10);
assert.equal(editor.setViewSide('front'), true);
assert.equal(editor.state.parts[0].x, 10);
assert.equal(editor.state.parts[0].y, 12);

editor.render(editor.state, sandbox.canvas);
assert.ok(contextCalls.some(([name]) => name === 'moveTo'), 'contour render should use path drawing when geometry is available');

contextCalls.length = 0;
editor.loadResult({
  board: { width: 3000, height: 1500 },
  parts: [],
  unplacedParts: [],
});
editor.render(editor.state, sandbox.canvas);
assert.equal(contextCalls.filter(([name]) => name === 'moveTo').length, 47, 'large boards should use a denser adaptive grid');
assert.equal(contextCalls.filter(([name]) => name === 'lineTo').length, 47, 'large boards should use a denser adaptive grid');
assert.ok(!contextCalls.some(([name, value]) => name === 'fillText' && String(value || '').startsWith('sheet=')), 'canvas render should not paint viewport debug text into the board area');

contextCalls.length = 0;
editor.loadResult({
  board: { width: 120, height: 80 },
  unplacedParts: [{ id: 'unplaced-1' }],
});
editor.render(editor.state, sandbox.canvas);
assert.ok(!contextCalls.some(([name, value]) => name === 'fillText' && value === 'unplaced-1'), 'canvas render should not paint unplaced-part debug labels into the board area');

contextCalls.length = 0;
editor.loadResult({
  board: { width: 3000, height: 1500 },
  contours: [
    {
      contour_id: '9',
      boundingBox: { width: 27.6573, height: 20.3394 },
      geometry: {
        v: 1,
        q: 3,
        qa: 3,
        r: [
          [0, [
            ['P', 1, [0, 0, 27.6573, 0, 27.6573, 20.3394, 0, 20.3394]],
          ]],
        ],
      },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-1',
      width: 3000,
      height: 1500,
      parts: [
        {
          id: 'tiny-dot-regression',
          contour_id: '9',
          front: { x: 100, y: 120, rotation: 0 },
          boundingBox: { width: 27.6573, height: 20.3394 },
          selected: false,
        },
      ],
      unplacedParts: [],
    },
  ],
});

const liveStyleGeometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
assert.ok(liveStyleGeometry, 'semantic geometry with q=3 and direct mm coordinates should still resolve');
assert.ok(liveStyleGeometry.bounds.width > 20, 'geometry width should stay in mm scale instead of collapsing to a dot');
assert.ok(liveStyleGeometry.bounds.height > 15, 'geometry height should stay in mm scale instead of collapsing to a dot');

editor.loadResult({
  board: { width: 200, height: 120 },
  contours: [
    {
      contour_id: 'topology-preferred',
      boundingBox: { width: 20, height: 10 },
      geometry: {
        v: 1,
        q: 0,
        qa: 0,
        r: [
          [0, [
            ['L', 0, 0, 4, 0],
          ]],
        ],
        topology: {
          r: [
            [0, [
              ['P', 1, [0, 0, 20, 0, 20, 10, 0, 10]],
            ]],
          ],
        },
      },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-topology',
      width: 200,
      height: 120,
      parts: [
        {
          id: 'topology-part',
          contour_id: 'topology-preferred',
          front: { x: 30, y: 20, rotation: 0 },
          boundingBox: { width: 20, height: 10 },
          selected: false,
        },
      ],
      unplacedParts: [],
    },
  ],
});

const topologyPreferredGeometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
assert.ok(topologyPreferredGeometry, 'topology semantic geometry should resolve in the result editor');
assert.ok(approxEqual(topologyPreferredGeometry.bounds.width, 20, 0.01), 'result editor should prefer topology.r over raw geometry.r width');
assert.ok(approxEqual(topologyPreferredGeometry.bounds.height, 10, 0.01), 'result editor should prefer topology.r over raw geometry.r height');
assert.equal(topologyPreferredGeometry.renderMode, 'fill', 'topology semantic geometry should render as filled closed geometry');

editor.loadResult({
  board: { width: 200, height: 120 },
  contours: [
    {
      contour_id: 'floating-close',
      boundingBox: { width: 20, height: 10 },
      geometry: {
        v: 1,
        q: 0,
        qa: 3,
        r: [
          [0, [
            ['L', 0, 0, 20, 0],
          ]],
        ],
        topology: {
          r: [
            {
              isHole: false,
              primitives: [
                ['L', 0, 0, 20, 0],
                ['L', 20, 0, 20, 10],
                ['L', 20, 10, 0, 10],
                ['L', 0, 10, 0, 0.0000000000001],
              ],
            },
            {
              isHole: true,
              primitives: [
                ['C', 10, 5, 2],
              ],
            },
          ],
        },
      },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-floating-close',
      width: 200,
      height: 120,
      parts: [
        {
          id: 'floating-close-part',
          contour_id: 'floating-close',
          front: { x: 40, y: 20, rotation: 0 },
          boundingBox: { width: 20, height: 10 },
          selected: false,
        },
      ],
      unplacedParts: [],
    },
  ],
});

const floatingCloseGeometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
assert.ok(floatingCloseGeometry, 'topology geometry with tiny floating closure drift should resolve');
assert.equal(floatingCloseGeometry.renderMode, 'fill', 'tiny floating closure drift should still be treated as a closed outer loop');
assert.equal(floatingCloseGeometry.holes.length, 1, 'closed topology geometry should preserve hole rings under fill rendering');

editor.loadResult({
  board: { width: 200, height: 120 },
  contours: [
    {
      contour_id: 'topology-mixed-open',
      boundingBox: { width: 20, height: 10 },
      geometry: {
        v: 1,
        q: 0,
        qa: 0,
        topology: {
          r: [
            {
              isHole: false,
              closed: true,
              primitives: [
                ['L', 0, 0, 20, 0],
                ['L', 20, 0, 20, 10],
                ['L', 20, 10, 0, 10],
                ['L', 0, 10, 0, 0],
              ],
            },
            {
              isHole: false,
              closed: false,
              primitives: [
                ['L', 5, 5, 15, 5],
              ],
            },
          ],
        },
      },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-topology-mixed-open',
      width: 200,
      height: 120,
      parts: [
        {
          id: 'topology-mixed-open-part',
          contour_id: 'topology-mixed-open',
          front: { x: 40, y: 20, rotation: 0 },
          boundingBox: { width: 20, height: 10 },
          selected: false,
        },
      ],
      unplacedParts: [],
    },
  ],
});

const topologyMixedOpenGeometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
assert.ok(topologyMixedOpenGeometry, 'mixed topology geometry should resolve');
assert.equal(topologyMixedOpenGeometry.renderMode, 'stroke', 'mixed topology geometry should render as CAD linework when auxiliary open segments are present');
assert.equal(topologyMixedOpenGeometry.paths.length, 2, 'mixed topology geometry should preserve auxiliary open paths for overlay rendering');

contextCalls.length = 0;
editor.render(editor.state, sandbox.canvas);
assert.ok(!contextCalls.some(([name]) => name === 'fill' && name !== 'fillStyle'), 'mixed topology linework should not fill the contour body');
assert.ok(!contextCalls.some(([name]) => name === 'fillText'), 'mixed topology linework should not paint a part label over the CAD outline');

editor.loadResult({
  board: { width: 200, height: 120 },
  contours: [
    {
      contour_id: 'topology-plus-raw-open',
      boundingBox: { width: 20, height: 10 },
      geometry: {
        v: 1,
        q: 0,
        qa: 0,
        r: [
          {
            isHole: false,
            closed: false,
            primitives: [
              ['L', 5, 5, 15, 5],
            ],
          },
        ],
        topology: {
          r: [
            {
              isHole: false,
              closed: true,
              primitives: [
                ['L', 0, 0, 20, 0],
                ['L', 20, 0, 20, 10],
                ['L', 20, 10, 0, 10],
                ['L', 0, 10, 0, 0],
              ],
            },
            {
              isHole: true,
              closed: true,
              primitives: [
                ['C', 10, 5, 2],
              ],
            },
          ],
        },
      },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-topology-plus-raw-open',
      width: 200,
      height: 120,
      parts: [
        {
          id: 'topology-plus-raw-open-part',
          contour_id: 'topology-plus-raw-open',
          front: { x: 40, y: 20, rotation: 0 },
          boundingBox: { width: 20, height: 10 },
          selected: false,
        },
      ],
      unplacedParts: [],
    },
  ],
});

const topologyPlusRawOpenGeometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
assert.ok(topologyPlusRawOpenGeometry, 'mixed raw/topology geometry should resolve');
assert.equal(topologyPlusRawOpenGeometry.renderMode, 'stroke', 'raw open helper paths should force CAD stroke rendering even when topology rings are closed');
assert.equal(topologyPlusRawOpenGeometry.holes.length, 1, 'mixed raw/topology geometry should preserve topology holes');
assert.equal(topologyPlusRawOpenGeometry.paths.length, 3, 'mixed raw/topology geometry should include both topology rings and raw open helper paths');

contextCalls.length = 0;
editor.render(editor.state, sandbox.canvas);
assert.ok(!contextCalls.some(([name]) => name === 'fill' && name !== 'fillStyle'), 'raw open helper paths should suppress filled body rendering');
assert.ok(!contextCalls.some(([name]) => name === 'fillText'), 'raw open helper paths should suppress part labels in CAD stroke mode');

editor.loadResult({
  board: { width: 200, height: 120 },
  contours: [
    {
      contour_id: 'topology-boundary-duplicate-open',
      boundingBox: { width: 20, height: 30 },
      geometry: {
        v: 1,
        q: 0,
        qa: 0,
        r: [
          {
            isHole: false,
            closed: false,
            primitives: [
              ['P', 0, [2, 30, 0, 30, 0, 28]],
            ],
          },
          {
            isHole: false,
            closed: false,
            primitives: [
              ['L', 10, 20, 10, 25],
            ],
          },
        ],
        topology: {
          r: [
            {
              isHole: false,
              closed: true,
              primitives: [
                ['L', 20, 30, 2, 30],
                ['A', 2, 28, 2, 90, 180, true],
                ['L', 0, 28, 0, 0],
                ['L', 0, 0, 20, 0],
                ['L', 20, 0, 20, 30],
              ],
            },
          ],
        },
      },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-topology-boundary-duplicate-open',
      width: 200,
      height: 120,
      parts: [
        {
          id: 'topology-boundary-duplicate-open-part',
          contour_id: 'topology-boundary-duplicate-open',
          front: { x: 40, y: 20, rotation: 0 },
          boundingBox: { width: 20, height: 30 },
          selected: false,
        },
      ],
      unplacedParts: [],
    },
  ],
});

const topologyBoundaryDuplicateGeometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
assert.ok(topologyBoundaryDuplicateGeometry, 'boundary-duplicate raw path geometry should resolve');
assert.equal(topologyBoundaryDuplicateGeometry.renderMode, 'stroke', 'internal helper lines should still keep CAD stroke rendering');
assert.equal(topologyBoundaryDuplicateGeometry.paths.length, 2, 'raw paths that only duplicate the topology boundary should be discarded while keeping true helper lines');

editor.loadResult({
  board: { width: 200, height: 120 },
  contours: [
    {
      contour_id: 'arc-qa3-deg',
      boundingBox: { width: 15, height: 10 },
      geometry: {
        v: 1,
        q: 0,
        qa: 3,
        topology: {
          r: [
            {
              isHole: false,
              primitives: [
                ['L', 0, 0, 10, 0],
                ['A', 10, 5, 5, 270, 90, true],
                ['L', 10, 10, 0, 10],
                ['L', 0, 10, 0, 0],
              ],
            },
          ],
        },
      },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-arc-qa3-deg',
      width: 200,
      height: 120,
      parts: [
        {
          id: 'arc-qa3-deg-part',
          contour_id: 'arc-qa3-deg',
          front: { x: 30, y: 20, rotation: 0 },
          boundingBox: { width: 15, height: 10 },
          selected: false,
        },
      ],
      unplacedParts: [],
    },
  ],
});

const arcQa3Geometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
assert.ok(arcQa3Geometry, 'qa=3 arc geometry should resolve');
assert.equal(arcQa3Geometry.renderMode, 'fill', 'qa=3 arc geometry should still render as a closed filled contour');
assert.ok(approxEqual(arcQa3Geometry.bounds.width, 15, 0.1), 'raw degree arc payload with qa=3 should preserve the full arc span');
assert.ok(arcQa3Geometry.outer.some((point) => point.x > 14.5), 'arc discretization should include the semicircle bulge instead of collapsing into a notch');

editor.loadResult({
  board: { width: 200, height: 120 },
  contours: [
    {
      contour_id: 'spline-nurbs',
      boundingBox: { width: 10, height: 7.5 },
      geometry: {
        v: 1,
        q: 0,
        qa: 0,
        r: [
          [0, [
            ['S', 3, 0, [0, 0, 0, 10, 10, 10, 10, 0], [0, 0, 0, 0, 1, 1, 1, 1], [1, 1, 1, 1]],
          ]],
        ],
      },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-spline-nurbs',
      width: 200,
      height: 120,
      parts: [
        {
          id: 'spline-nurbs-part',
          contour_id: 'spline-nurbs',
          front: { x: 40, y: 20, rotation: 0 },
          boundingBox: { width: 10, height: 7.5 },
          selected: false,
        },
      ],
      unplacedParts: [],
    },
  ],
});

const splineNurbsGeometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
const splineNurbsPart = editor.state.parts[0];
assert.ok(splineNurbsGeometry, 'rational spline geometry should resolve');
assert.equal(splineNurbsGeometry.renderMode, 'stroke', 'open spline geometry should render in stroke mode');
assert.ok(approxEqual(splineNurbsGeometry.bounds.width, 10, 0.05), 'clamped cubic spline should stay within its endpoint span');
assert.ok(approxEqual(splineNurbsGeometry.bounds.height, 7.5, 0.15), 'clamped cubic spline should match the expected Bezier bulge height');
assert.ok(Math.min(...splineNurbsGeometry.paths[0].points.map((point) => point.x)) >= splineNurbsPart.x - 0.001, 'spline sampling should not overshoot left of the control hull');
assert.ok(Math.max(...splineNurbsGeometry.paths[0].points.map((point) => point.x)) <= splineNurbsPart.x + 10.001, 'spline sampling should not overshoot right of the control hull');
assert.ok(Math.max(...splineNurbsGeometry.paths[0].points.map((point) => point.y)) <= splineNurbsPart.y + 7.6, 'spline sampling should honor the rational spline arc instead of Catmull-Rom overshoot');

editor.loadResult({
  board: { width: 200, height: 120 },
  contours: [
    {
      contour_id: 'ellipse-1',
      boundingBox: { width: 10, height: 4 },
      geometry: {
        v: 1,
        q: 0,
        qa: 0,
        r: [
          [0, [
            ['E', 5, 2, 5, 0, 0.4, 0, Math.PI * 2, true],
          ]],
        ],
      },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-ellipse',
      width: 200,
      height: 120,
      parts: [
        {
          id: 'ellipse-part',
          contour_id: 'ellipse-1',
          front: { x: 40, y: 20, rotation: 0 },
          boundingBox: { width: 10, height: 4 },
          selected: false,
        },
      ],
      unplacedParts: [],
    },
  ],
});

const ellipseGeometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
assert.ok(ellipseGeometry, 'semantic ellipse geometry should resolve in the result editor');
assert.ok(approxEqual(ellipseGeometry.bounds.width, 10, 0.2), 'semantic ellipse width should stay close to the contour bounding box');
assert.ok(approxEqual(ellipseGeometry.bounds.height, 4, 0.2), 'semantic ellipse height should stay close to the contour bounding box');
assert.ok(ellipseGeometry.outer.length >= 9, 'semantic ellipse should be discretized into multiple points');

editor.loadResult({
  board: { width: 120, height: 80 },
  contours: [
    {
      contour_id: 'multi-outer',
      boundingBox: { width: 30, height: 10 },
      geometry: {
        v: 1,
        q: 0,
        qa: 0,
        r: [
          [0, [
            ['P', 1, [0, 0, 10, 0, 10, 10, 0, 10]],
          ]],
          [0, [
            ['P', 1, [20, 0, 30, 0, 30, 10, 20, 10]],
          ]],
        ],
      },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-multi-outer',
      width: 120,
      height: 80,
      parts: [
        {
          id: 'multi-outer-part',
          contour_id: 'multi-outer',
          front: { x: 40, y: 20, rotation: 0 },
          boundingBox: { width: 30, height: 10 },
          selected: false,
        },
      ],
      unplacedParts: [],
    },
  ],
});

const multiOuterGeometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
assert.ok(multiOuterGeometry, 'multi-outer semantic contour should resolve');
assert.equal(multiOuterGeometry.outers.length, 2, 'result editor should preserve all outer rings from semantic geometry');
assert.ok(approxEqual(multiOuterGeometry.bounds.width, 30, 0.001), 'multi-outer bounds should span the union of all outer rings');
assert.ok(approxEqual(multiOuterGeometry.bounds.height, 10, 0.001), 'multi-outer bounds height should match the union of all outer rings');

editor.loadResult({
  board: { width: 120, height: 80 },
  contours: [
    {
      contour_id: 'raw-open',
      boundingBox: { width: 30, height: 10 },
      geometry: {
        v: 1,
        q: 0,
        qa: 0,
        r: [
          { isHole: false, closed: false, primitives: [['L', 0, 0, 10, 0], ['L', 10, 0, 10, 10]] },
          { isHole: false, closed: false, primitives: [['L', 20, 0, 30, 0], ['L', 30, 0, 30, 10]] },
        ],
        topology: {
          v: 1,
          q: 0,
          qa: 0,
          r: [],
        },
      },
    },
  ],
  sheets: [
    {
      sheetId: 'sheet-raw-open',
      width: 120,
      height: 80,
      parts: [
        {
          id: 'raw-open-part',
          contour_id: 'raw-open',
          front: { x: 40, y: 20, rotation: 0 },
          boundingBox: { width: 30, height: 10 },
          selected: false,
        },
      ],
      unplacedParts: [],
    },
  ],
});

const rawOpenGeometry = editor.resolveContourGeometry(editor.state, editor.state.parts[0]);
assert.ok(rawOpenGeometry, 'raw open semantic geometry should resolve');
assert.equal(rawOpenGeometry.renderMode, 'stroke', 'raw open semantic geometry should render in stroke mode');
assert.equal(rawOpenGeometry.paths.length, 2, 'raw open semantic geometry should preserve both source paths');
assert.ok(approxEqual(rawOpenGeometry.bounds.width, 30, 0.001), 'raw open semantic bounds should span all raw paths');

const exported = editor.exportResult(editor.state);
const imported = editor.importResult(exported);
assert.deepStrictEqual(imported.board, editor.state.board);
assert.equal(imported.unplacedParts.length, editor.state.unplacedParts.length);

console.log('result_editor tests passed');
