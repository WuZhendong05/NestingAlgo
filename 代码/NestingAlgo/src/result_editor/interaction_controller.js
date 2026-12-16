(function (global) {
  const state = () => global.ResultEditor.state;
  const renderAll = () => global.ResultEditor.renderAll?.();
  const editor = () => global.ResultEditor;

  const getCanvasPoint = (event) => {
    const viewport = state().viewport;
    const boardHeight = state().board?.height || 0;
    return {
      x: (event.offsetX - viewport.offsetX) / viewport.zoom,
      y: boardHeight - ((event.offsetY - viewport.offsetY) / viewport.zoom),
    };
  };

  const hitTest = (x, y) => {
    const current = state();
    return [...current.parts].reverse().find((part) => {
      if (typeof editor().isPointInPart === 'function') {
        return editor().isPointInPart(current, part, { x, y });
      }
      return x >= part.x && y >= part.y && x <= part.x + part.width && y <= part.y + part.height;
    }) || null;
  };

  const setupInteractions = (canvas) => {
    const targetCanvas = canvas || global.document.getElementById('editorCanvas');
    if (!targetCanvas || typeof targetCanvas.addEventListener !== 'function') {
      return;
    }

    let dragId = null;
    let lastPoint = null;
    let lastRawPoint = null;
    let dragMode = null;

    const isEditMode = () => String(state().interactionMode || '').toLowerCase() === 'edit';

    targetCanvas.addEventListener('mousedown', (event) => {
      if (!isEditMode()) {
        return;
      }
      const point = getCanvasPoint(event);
      const part = hitTest(point.x, point.y);
      dragMode = part ? 'move' : 'pan';
      dragId = part ? part.id : null;
      lastPoint = point;
      lastRawPoint = { x: event.offsetX, y: event.offsetY };
      if (part) {
        global.ResultEditor.selectPart(part.id);
        renderAll();
      } else {
        state().dragState = { type: 'pan' };
        renderAll();
      }
    });

    targetCanvas.addEventListener('mousemove', (event) => {
      if (!isEditMode()) {
        return;
      }
      if (!dragMode || !lastPoint) {
        return;
      }
      const point = getCanvasPoint(event);
      const current = state();
      const dx = point.x - lastPoint.x;
      const dy = point.y - lastPoint.y;
      const rawDx = event.offsetX - lastRawPoint.x;
      const rawDy = event.offsetY - lastRawPoint.y;
      if (dragMode === 'move' && dragId) {
        global.ResultEditor.movePart(dragId, dx, dy);
      } else if (dragMode === 'pan') {
        current.viewport.offsetX += rawDx;
        current.viewport.offsetY += rawDy;
      }
      lastPoint = point;
      lastRawPoint = { x: event.offsetX, y: event.offsetY };
      renderAll();
    });

    const finishDrag = () => {
      dragId = null;
      lastPoint = null;
      lastRawPoint = null;
      dragMode = null;
      state().dragState = null;
    };

    targetCanvas.addEventListener('mouseup', finishDrag);
    targetCanvas.addEventListener('mouseleave', finishDrag);

    if (typeof targetCanvas.addEventListener === 'function') {
      targetCanvas.addEventListener('wheel', (event) => {
        if (!isEditMode()) {
          return;
        }
        if (typeof event.preventDefault === 'function') {
          event.preventDefault();
        }
        const viewport = state().viewport;
        const factor = event.deltaY > 0 ? 0.9 : 1.1;
        viewport.zoom = Math.min(8, Math.max(0.1, viewport.zoom * factor));
        renderAll();
      }, { passive: false });
    }

    global.addEventListener?.('keydown', (event) => {
      if (!isEditMode()) {
        return;
      }
      const selectedId = state().selectedPartId;
      if (!selectedId && event.key !== 'z') {
        return;
      }
      if (event.key === 'r' && selectedId) {
        if (global.ResultEditor.rotatePart(selectedId)) {
          renderAll();
        }
      }
      if (event.key === 'Delete' && selectedId) {
        if (global.ResultEditor.deletePart(selectedId)) {
          renderAll();
        }
      }
      if ((event.ctrlKey || event.metaKey) && event.key.toLowerCase() === 'z') {
        if (event.shiftKey && typeof global.ResultEditor.redo === 'function') {
          if (global.ResultEditor.redo()) {
            renderAll();
          }
        } else {
          if (global.ResultEditor.undo()) {
            renderAll();
          }
        }
      }
    });
  };

  global.ResultEditor = global.ResultEditor || {};
  global.ResultEditor.setupInteractions = setupInteractions;
})(globalThis);
