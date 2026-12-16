(function (global) {
  const sanitize = (value) => {
    if (Array.isArray(value)) {
      return value.map((item) => sanitize(item));
    }
    if (value && typeof value === 'object') {
      const copy = {};
      for (const [key, entry] of Object.entries(value)) {
        copy[key] = sanitize(entry);
      }
      return copy;
    }
    return value;
  };

  const serializeState = (editorState) => JSON.stringify({
    taskId: editorState.taskId || null,
    taskStatus: editorState.taskStatus || null,
    sourceRequestHash: editorState.sourceRequestHash || null,
    partGap: editorState.partGap || 0,
    activeSheetId: editorState.activeSheetId || null,
    board: editorState.board,
    parts: editorState.parts,
    unplacedParts: editorState.unplacedParts,
    contours: Array.from(editorState.contours?.values?.() || []),
    sheets: Array.from(editorState.sheets?.values?.() || []),
    selection: editorState.selection || null,
    viewport: editorState.viewport || null,
  });

  const exportResult = (editorState) => {
    for (const sheet of editorState.sheets?.values() || []) {
      if (sheet.previewDirty) {
        global.ResultEditor.ensureSheetPreviewSvgs(sheet);
      }
    }
    return serializeState(editorState);
  };

  const importResult = (text) => {
    if (typeof text === 'string') {
      return sanitize(JSON.parse(text));
    }
    return sanitize(text);
  };

  global.ResultEditor = global.ResultEditor || {};
  global.ResultEditor.exportResult = exportResult;
  global.ResultEditor.importResult = importResult;
})(globalThis);
