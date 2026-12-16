(function (global) {
  const editor = () => global.ResultEditor;
  const getState = () => editor().state;
  const byId = (id) => global.document.getElementById(id);

  const ui = {
    dom: null,
    partPickerOpen: false,
    needsViewportFit: true,
    baseZoom: null,
    drag: null,
    measurement: {
      active: false,
      firstPoint: null,
      secondPoint: null,
      hoverPoint: null,
    },
  };

  const thumbTones = ['tone-a', 'tone-b', 'tone-c', 'tone-d', 'tone-e'];
  const thumbShapes = ['shape-a', 'shape-b', 'shape-c', 'shape-d', 'shape-e'];

  const escapeHtml = (value) => String(value == null ? '' : value)
    .replaceAll('&', '&amp;')
    .replaceAll('<', '&lt;')
    .replaceAll('>', '&gt;')
    .replaceAll('"', '&quot;')
    .replaceAll("'", '&#39;');

  const hashString = (value) => {
    const text = String(value || '');
    let hash = 0;
    for (let index = 0; index < text.length; index += 1) {
      hash = ((hash << 5) - hash) + text.charCodeAt(index);
      hash |= 0;
    }
    return Math.abs(hash);
  };

  const getThumbVariant = (value) => {
    const hash = hashString(value);
    return {
      tone: thumbTones[hash % thumbTones.length],
      shape: thumbShapes[Math.floor(hash / thumbTones.length) % thumbShapes.length],
    };
  };

  const formatScalar = (value, digits = 1) => {
    const numeric = Number(value);
    if (!Number.isFinite(numeric)) {
      return '—';
    }
    if (Math.abs(numeric - Math.round(numeric)) < 0.001) {
      return String(Math.round(numeric));
    }
    return numeric.toFixed(digits);
  };

  const formatCoord = (value) => {
    const numeric = Number(value);
    return Number.isFinite(numeric) ? numeric.toFixed(1) : '—';
  };

  const formatPercent = (value) => {
    const numeric = Number(value);
    if (!Number.isFinite(numeric)) {
      return '0.0%';
    }
    const percent = numeric <= 1.0001 ? numeric * 100 : numeric;
    if (percent > 0 && percent < 0.01) {
      return `${percent.toFixed(4)}%`;
    }
    if (percent > 0 && percent < 0.1) {
      return `${percent.toFixed(3)}%`;
    }
    if (percent > 0 && percent < 1) {
      return `${percent.toFixed(2)}%`;
    }
    return `${percent.toFixed(1)}%`;
  };

  const getPercentValue = (value) => {
    const numeric = Number(value);
    if (!Number.isFinite(numeric)) {
      return 0;
    }
    return numeric <= 1.0001 ? numeric * 100 : numeric;
  };

  const formatSheetSize = (sheet) => `${formatScalar(sheet?.width, 0)} × ${formatScalar(sheet?.height, 0)} × ${formatScalar(sheet?.thickness, 0)} mm`;
  const formatPartSize = (part) => `${formatScalar(part?.baseWidth ?? part?.width, 0)} × ${formatScalar(part?.baseHeight ?? part?.height, 0)} mm`;

  const formatCompactSheetId = (value) => {
    const rawId = String(value || '').trim();
    if (!rawId || rawId.length <= 15) {
      return rawId;
    }
    return `${rawId.slice(0, 8)}..${rawId.slice(-5)}`;
  };

  const getSheetDisplayName = (sheet) => {
    if (!sheet) {
      return '—';
    }
    const rawId = String(sheet.sheetNo || sheet.sheetId || '').trim();
    if (rawId) {
      return rawId;
    }
    const explicitSeq = Number(sheet.seqNo);
    return Number.isFinite(explicitSeq) && explicitSeq > 0 ? `#${explicitSeq}` : '—';
  };

  const getPartDisplayName = (part) => {
    if (!part) {
      return '—';
    }
    return part.morderNo || part.name || part.id || '—';
  };

  const sortSheets = (left, right) => {
    const leftNo = String(left?.sheetNo || left?.sheetId || '');
    const rightNo = String(right?.sheetNo || right?.sheetId || '');
    if (leftNo && rightNo && leftNo !== rightNo) {
      return leftNo.localeCompare(rightNo);
    }
    const leftSeq = Number(left?.seqNo || 0);
    const rightSeq = Number(right?.seqNo || 0);
    if (leftSeq !== rightSeq) {
      return leftSeq - rightSeq;
    }
    return leftNo.localeCompare(rightNo);
  };

  const getActiveSheet = () => {
    const state = getState();
    return state.activeSheetId ? state.sheets.get(state.activeSheetId) || null : null;
  };

  const getSelectedPart = () => {
    const state = getState();
    return state.parts.find((part) => part.id === state.selectedPartId) || null;
  };

  const getSelectedAddPart = () => {
    const state = getState();
    return state.unplacedParts.find((part) => part.id === state.selectedAddPartId) || state.unplacedParts[0] || null;
  };

  const isEditMode = () => getState().interactionMode === 'edit';

  const getViewSideLabel = () => (getState().viewSide === 'back' ? '反面' : '正面');

  const getSheetStatusMeta = (sheet, state = getState()) => {
    const active = sheet?.sheetId === state.activeSheetId;
    if (active) {
      return isEditMode()
        ? { text: '编辑中', badgeClass: 'running' }
        : { text: '预览中', badgeClass: 'running' };
    }
    if (!sheet) {
      return { text: '草稿', badgeClass: 'muted' };
    }
    if (sheet.status === '草稿' || (!Array.isArray(sheet.parts) || sheet.parts.length === 0)) {
      return { text: '草稿', badgeClass: 'muted' };
    }
    return { text: '已经完成', badgeClass: 'success' };
  };

  const cacheDom = () => {
    ui.dom = {
      sheetTypeSelect: byId('sheetTypeSelect'),
      addSheetBtn: byId('addSheetBtn'),
      sheetTableBody: byId('sheetTableBody'),
      workpieceTableBody: byId('workpieceTableBody'),
      workpieceHint: byId('workpieceHint'),
      finishBtn: byId('finishBtn'),
      previewModeBtn: byId('previewModeBtn'),
      editModeBtn: byId('editModeBtn'),
      addPartPicker: byId('addPartPicker'),
      addPartPickerBtn: byId('addPartPickerBtn'),
      addPartOptions: byId('addPartOptions'),
      addPartCurrentThumb: byId('addPartCurrentThumb'),
      addPartCurrentName: byId('addPartCurrentName'),
      addPartCurrentMeta: byId('addPartCurrentMeta'),
      addPartBtn: byId('addPartBtn'),
      moveXInput: byId('moveXInput'),
      moveYInput: byId('moveYInput'),
      rotateInput: byId('rotateInput'),
      moveBtn: byId('moveBtn'),
      rotateBtn: byId('rotateBtn'),
      backViewBtn: byId('backViewBtn'),
      measureBtn: byId('measureBtn'),
      clearMeasureBtn: byId('clearMeasureBtn'),
      undoBtn: byId('undoBtn'),
      redoBtn: byId('redoBtn'),
      applyBtn: byId('applyBtn'),
      discardBtn: byId('discardBtn'),
      metaTaskId: byId('metaTaskId'),
      metaSheetId: byId('metaSheetId'),
      metaWorkpieceId: byId('metaWorkpieceId'),
      currentSheetChip: byId('currentSheetChip'),
      currentWorkpieceChip: byId('currentWorkpieceChip'),
      zoomLabel: byId('zoomLabel'),
      coordinateChip: byId('coordinateChip'),
      measureChip: byId('measureChip'),
      unplacedCountChip: byId('unplacedCountChip'),
      editorNotice: byId('editorNotice'),
      sheetOverlayId: byId('sheetOverlayId'),
      sheetOverlaySize: byId('sheetOverlaySize'),
      sheetOverlayUtil: byId('sheetOverlayUtil'),
      sheetOverlayGap: byId('sheetOverlayGap'),
      currentWorkpieceOverlay: byId('currentWorkpieceOverlay'),
      editorStage: byId('editorStage'),
      boardDrawing: byId('boardDrawing'),
      svgPreviewStage: byId('svgPreviewStage'),
      editorCanvas: byId('editorCanvas'),
      measureLayer: byId('measureLayer'),
      measureLine: byId('measureLine'),
      measureStartPoint: byId('measureStartPoint'),
      measureEndPoint: byId('measureEndPoint'),
      measureLabel: byId('measureLabel'),
      stageEmpty: byId('stageEmpty'),
    };
  };

  let noticeTimer = null;

  const showEditorNotice = (message, level = 'error') => {
    const el = ui.dom?.editorNotice;
    if (!el) {
      return;
    }
    const text = String(message || '').trim();
    if (!text) {
      el.hidden = true;
      el.textContent = '';
      el.className = 'editor-notice';
      return;
    }
    el.hidden = false;
    el.textContent = text;
    el.className = `editor-notice is-${level === 'info' || level === 'success' ? level : 'error'}`;
    if (noticeTimer) {
      global.clearTimeout(noticeTimer);
    }
    noticeTimer = global.setTimeout(() => {
      if (ui.dom?.editorNotice === el) {
        el.hidden = true;
        el.textContent = '';
        el.className = 'editor-notice';
      }
      noticeTimer = null;
    }, level === 'error' ? 6000 : 3500);
  };

  const setDisabled = (element, disabled) => {
    if (!element) {
      return;
    }
    element.disabled = disabled;
    element.style.opacity = disabled ? '0.45' : '1';
  };

  const getMeasurementDistance = (startPoint, endPoint) => Math.hypot(endPoint.x - startPoint.x, endPoint.y - startPoint.y);

  const getMeasurementSummary = () => {
    if (ui.measurement.firstPoint && ui.measurement.secondPoint) {
      return `${getMeasurementDistance(ui.measurement.firstPoint, ui.measurement.secondPoint).toFixed(1)} mm`;
    }
    if (ui.measurement.firstPoint && ui.measurement.hoverPoint) {
      return `${getMeasurementDistance(ui.measurement.firstPoint, ui.measurement.hoverPoint).toFixed(1)} mm`;
    }
    if (ui.measurement.active) {
      return ui.measurement.firstPoint ? '请选择第 2 点' : '请选择第 1 点';
    }
    return '未测量';
  };

  const setText = (element, value) => {
    if (element) {
      element.textContent = value;
    }
  };

  const setTextWithTitle = (element, value, title) => {
    if (!element) {
      return;
    }
    element.textContent = value;
    const tooltip = String(title == null ? '' : title).trim();
    if (tooltip) {
      element.setAttribute('title', tooltip);
      return;
    }
    element.removeAttribute('title');
  };

  const clearMeasurement = () => {
    ui.measurement = {
      active: false,
      firstPoint: null,
      secondPoint: null,
      hoverPoint: null,
    };
  };

  const togglePartPicker = (forceOpen) => {
    ui.partPickerOpen = typeof forceOpen === 'boolean' ? forceOpen : !ui.partPickerOpen;
    renderAddPartPicker();
  };

  const ensureCanvasSize = () => {
    const { editorCanvas, boardDrawing } = ui.dom;
    if (!editorCanvas || !boardDrawing) {
      return false;
    }
    const rect = boardDrawing.getBoundingClientRect();
    if (!rect.width || !rect.height) {
      return false;
    }
    const dpr = global.devicePixelRatio || 1;
    const width = Math.max(1, Math.floor(rect.width * dpr));
    const height = Math.max(1, Math.floor(rect.height * dpr));
    if (editorCanvas.width !== width) {
      editorCanvas.width = width;
    }
    if (editorCanvas.height !== height) {
      editorCanvas.height = height;
    }
    editorCanvas.style.width = `${rect.width}px`;
    editorCanvas.style.height = `${rect.height}px`;
    editor().updateViewport({ canvasWidth: rect.width, canvasHeight: rect.height, devicePixelRatio: dpr });
    const state = getState();
    if (ui.needsViewportFit && state.board.width > 0 && state.board.height > 0) {
      editor().fitViewportToBoard();
      ui.baseZoom = getState().viewport.zoom || 1;
      ui.needsViewportFit = false;
    } else if (ui.baseZoom == null && state.board.width > 0 && state.board.height > 0) {
      ui.baseZoom = state.viewport.zoom || 1;
    }
    return true;
  };

  const getCanvasClientRect = () => ui.dom.editorCanvas?.getBoundingClientRect() || null;

  const worldPointToLocal = (point) => {
    const state = getState();
    const viewport = state.viewport || { zoom: 1, offsetX: 0, offsetY: 0 };
    return {
      x: viewport.offsetX + point.x * viewport.zoom,
      y: viewport.offsetY + (state.board.height - point.y) * viewport.zoom,
    };
  };

  const getBoardPointFromClient = (event, allowOutside = false) => {
    const rect = getCanvasClientRect();
    const state = getState();
    if (!rect || state.board.width <= 0 || state.board.height <= 0) {
      return null;
    }
    if (!allowOutside && (event.clientX < rect.left || event.clientX > rect.right || event.clientY < rect.top || event.clientY > rect.bottom)) {
      return null;
    }
    const localX = event.clientX - rect.left;
    const localY = event.clientY - rect.top;
    return {
      x: (localX - state.viewport.offsetX) / state.viewport.zoom,
      y: state.board.height - ((localY - state.viewport.offsetY) / state.viewport.zoom),
    };
  };

  const setMeasurePoint = (element, point, isPreview) => {
    if (!element) {
      return;
    }
    if (!point) {
      element.style.display = 'none';
      element.classList.remove('preview');
      return;
    }
    element.style.display = 'block';
    element.setAttribute('cx', point.x.toFixed(2));
    element.setAttribute('cy', point.y.toFixed(2));
    element.classList.toggle('preview', Boolean(isPreview));
  };

  const renderMeasurement = () => {
    const rect = getCanvasClientRect();
    if (!rect) {
      return;
    }
    const localStart = ui.measurement.firstPoint ? worldPointToLocal(ui.measurement.firstPoint) : null;
    const endWorld = ui.measurement.secondPoint || ui.measurement.hoverPoint;
    const localEnd = endWorld ? worldPointToLocal(endWorld) : null;

    ui.dom.editorStage.classList.toggle('measuring', ui.measurement.active);
    ui.dom.measureBtn.classList.toggle('is-active', ui.measurement.active);
    setDisabled(ui.dom.clearMeasureBtn, !ui.measurement.firstPoint && !ui.measurement.secondPoint);
    ui.dom.measureLayer.setAttribute('viewBox', `0 0 ${rect.width} ${rect.height}`);

    if (localStart && localEnd) {
      ui.dom.measureLine.style.display = 'block';
      ui.dom.measureLine.setAttribute('x1', localStart.x.toFixed(2));
      ui.dom.measureLine.setAttribute('y1', localStart.y.toFixed(2));
      ui.dom.measureLine.setAttribute('x2', localEnd.x.toFixed(2));
      ui.dom.measureLine.setAttribute('y2', localEnd.y.toFixed(2));
    } else {
      ui.dom.measureLine.style.display = 'none';
    }

    setMeasurePoint(ui.dom.measureStartPoint, localStart, false);
    setMeasurePoint(ui.dom.measureEndPoint, localEnd, Boolean(localEnd) && !ui.measurement.secondPoint);

    if (localStart && localEnd) {
      ui.dom.measureLabel.style.display = 'inline-flex';
      ui.dom.measureLabel.textContent = `${getMeasurementDistance(ui.measurement.firstPoint, endWorld).toFixed(1)} mm`;
      ui.dom.measureLabel.style.left = `${((localStart.x + localEnd.x) / 2).toFixed(2)}px`;
      ui.dom.measureLabel.style.top = `${((localStart.y + localEnd.y) / 2).toFixed(2)}px`;
    } else {
      ui.dom.measureLabel.style.display = 'none';
    }
  };

  const renderPreviewSurface = () => {
    const sheet = getActiveSheet();
    const previewHost = ui.dom.svgPreviewStage;
    if (!previewHost) {
      return;
    }
    if (!sheet) {
      if (previewHost.dataset.svgKey !== '') {
        previewHost.innerHTML = '';
        previewHost.dataset.svgKey = '';
      }
      previewHost.classList.add('is-empty');
      return;
    }
    const side = getState().viewSide === 'back' ? 'back' : 'front';
    const svgText = side === 'back'
      ? (sheet.backPreviewSvg || '')
      : (sheet.frontPreviewSvg || '');
    const svgKey = `${sheet.sheetId || ''}:${side}:${svgText.length}`;
    if (previewHost.dataset.svgKey !== svgKey || previewHost.innerHTML !== svgText) {
      previewHost.innerHTML = svgText || '';
      previewHost.dataset.svgKey = svgKey;
    }
    previewHost.classList.toggle('is-empty', !svgText);
  };

  const syncMeta = () => {
    const state = getState();
    const sheet = getActiveSheet();
    const selected = getSelectedPart();
    const currentSheetLabel = getSheetDisplayName(sheet);
    const currentSheetCompactLabel = formatCompactSheetId(currentSheetLabel);
    const currentWorkpieceLabel = getPartDisplayName(selected);
    const zoomPercent = ui.baseZoom && ui.baseZoom > 0
      ? Math.round((state.viewport.zoom / ui.baseZoom) * 100)
      : 100;

    setText(ui.dom.metaTaskId, state.taskId || '未加载');
    setText(ui.dom.metaSheetId, currentSheetLabel);
    setText(ui.dom.metaWorkpieceId, currentWorkpieceLabel);
    setTextWithTitle(ui.dom.currentSheetChip, currentSheetCompactLabel, currentSheetLabel);
    setText(ui.dom.currentWorkpieceChip, currentWorkpieceLabel);
    setTextWithTitle(ui.dom.sheetOverlayId, currentSheetCompactLabel, currentSheetLabel);
    setText(ui.dom.sheetOverlaySize, sheet ? formatSheetSize(sheet) : '0 × 0 × 0 mm');
    setText(ui.dom.sheetOverlayUtil, sheet ? formatPercent(sheet.utilization) : '0.0%');
    setText(ui.dom.sheetOverlayGap, `间距 ${formatScalar(sheet?.partGap, 0)} mm`);
    setText(ui.dom.zoomLabel, `${zoomPercent}% · ${getViewSideLabel()}`);
    setText(ui.dom.measureChip, getMeasurementSummary());
    const unplacedTotal = typeof editor().getUnplacedInstanceTotal === 'function'
      ? editor().getUnplacedInstanceTotal()
      : state.unplacedParts.reduce((sum, part) => sum + Math.max(0, Math.floor(Number(part.quantity) || 1)), 0);
    setTextWithTitle(
      ui.dom.unplacedCountChip,
      String(unplacedTotal).padStart(2, '0'),
      `未排实例 ${unplacedTotal} · 种类 ${state.unplacedParts.length}`
    );
    setText(ui.dom.coordinateChip, selected
      ? `x ${formatCoord(selected.x)} · y ${formatCoord(selected.y)}`
      : 'x — · y —');
  };

  const updateToolbarFields = () => {
    const selected = getSelectedPart();
    if (!selected) {
      ui.dom.moveXInput.value = '';
      ui.dom.moveYInput.value = '';
      ui.dom.rotateInput.value = '';
      return;
    }
    ui.dom.moveXInput.value = Number(selected.moveOffsetX || 0).toFixed(1);
    ui.dom.moveYInput.value = Number(selected.moveOffsetY || 0).toFixed(1);
    ui.dom.rotateInput.value = Number(selected.rotation || 0).toFixed(0);
  };

  const renderInteractionMode = () => {
    const editing = isEditMode();
    ui.dom.editorStage.classList.toggle('is-preview', !editing);
    ui.dom.previewModeBtn.classList.toggle('is-active', !editing);
    ui.dom.previewModeBtn.setAttribute('aria-pressed', editing ? 'false' : 'true');
    ui.dom.editModeBtn.classList.toggle('is-active', editing);
    ui.dom.editModeBtn.setAttribute('aria-pressed', editing ? 'true' : 'false');
    renderPreviewSurface();
  };

  const renderViewMode = () => {
    const isBack = getState().viewSide === 'back';
    ui.dom.backViewBtn.classList.toggle('active', isBack);
    ui.dom.backViewBtn.setAttribute('aria-pressed', isBack ? 'true' : 'false');
  };

  const renderCommandState = () => {
    const state = getState();
    const editing = isEditMode();
    const hasUnplaced = state.unplacedParts.length > 0;
    setDisabled(ui.dom.addPartPickerBtn, !hasUnplaced);
    setDisabled(ui.dom.addPartBtn, !hasUnplaced);
    ui.dom.moveXInput.disabled = !editing;
    ui.dom.moveYInput.disabled = !editing;
    ui.dom.rotateInput.disabled = !editing;
    setDisabled(ui.dom.moveBtn, !editing || !state.selectedPartId);
    setDisabled(ui.dom.rotateBtn, !editing || !state.selectedPartId);
    setDisabled(ui.dom.undoBtn, !editing || state.history.length === 0);
    setDisabled(ui.dom.redoBtn, !editing || state.redoStack.length === 0);
    setDisabled(ui.dom.applyBtn, !editing);
    setDisabled(ui.dom.discardBtn, !editing || !state.appliedSnapshot);
  };

  const renderSheetTypeSelect = () => {
    const state = getState();
    const templates = state.sheetTemplates || [];
    const currentValue = ui.dom.sheetTypeSelect.value;
    if (!templates.length) {
      ui.dom.sheetTypeSelect.innerHTML = '<option value="">暂无可用板材类型</option>';
      setDisabled(ui.dom.addSheetBtn, true);
      return;
    }
    ui.dom.sheetTypeSelect.innerHTML = templates.map((item) => {
      return `<option value="${escapeHtml(item.type)}">${escapeHtml(item.type)} · ${escapeHtml(formatScalar(item.width, 0))} × ${escapeHtml(formatScalar(item.height, 0))} × ${escapeHtml(formatScalar(item.thickness, 0))}</option>`;
    }).join('');
    if (templates.some((item) => item.type === currentValue)) {
      ui.dom.sheetTypeSelect.value = currentValue;
    }
    setDisabled(ui.dom.addSheetBtn, false);
  };

  const renderSheetTable = () => {
    const state = getState();
    const sheets = Array.from(state.sheets.values()).sort(sortSheets);
    if (!sheets.length) {
      ui.dom.sheetTableBody.innerHTML = '<tr class="empty-row"><td colspan="5">当前暂无板材数据。</td></tr>';
      return;
    }
    ui.dom.sheetTableBody.innerHTML = sheets.map((sheet) => {
      const activeClass = sheet.sheetId === state.activeSheetId ? 'active' : '';
      const statusMeta = getSheetStatusMeta(sheet, state);
      const utilClass = getPercentValue(sheet.utilization) < 80 ? 'warn' : 'success';
      const displayName = getSheetDisplayName(sheet);
      const compactDisplayName = formatCompactSheetId(displayName);
      return `
        <tr class="${activeClass}" data-sheet-id="${escapeHtml(sheet.sheetId)}">
          <td class="sheet-name-cell">
            <span class="row-title" title="${escapeHtml(displayName)}">${escapeHtml(compactDisplayName)}</span>
            <span class="row-subtitle">${escapeHtml(sheet.sizeType || '未命名规格')}</span>
          </td>
          <td>${escapeHtml(formatSheetSize(sheet))}</td>
          <td class="center"><span class="badge ${utilClass}">${escapeHtml(formatPercent(sheet.utilization))}</span></td>
          <td class="center">${escapeHtml(formatScalar(sheet.partGap, 0))} mm</td>
          <td class="center"><span class="badge ${statusMeta.badgeClass}">${escapeHtml(statusMeta.text)}</span></td>
        </tr>
      `;
    }).join('');

    ui.dom.sheetTableBody.querySelectorAll('[data-sheet-id]').forEach((row) => {
      row.addEventListener('click', () => {
        if (editor().setActiveSheet(row.getAttribute('data-sheet-id'), { resetViewport: true })) {
          ui.needsViewportFit = true;
          ui.partPickerOpen = false;
          clearMeasurement();
          renderAll();
        }
      });
    });
  };

  const renderWorkpieceTable = () => {
    const state = getState();
    const items = state.parts;

    if (!items.length) {
      ui.dom.workpieceTableBody.innerHTML = '<tr class="empty-row"><td colspan="5">当前板材暂无工件</td></tr>';
      ui.dom.workpieceHint.textContent = '0 个工件';
      return;
    }

    ui.dom.workpieceHint.textContent = `${items.length} 个工件`;
    ui.dom.workpieceTableBody.innerHTML = items.map((item) => {
      const active = item.id === state.selectedPartId;
      const seqLabel = active ? `${escapeHtml(String(item.seq))}<span class="row-subtitle">当前操作</span>` : escapeHtml(String(item.seq));
      return `
        <tr class="${active ? 'active pinned' : ''}" data-workpiece-id="${escapeHtml(item.id)}">
          <td><span class="row-title">${seqLabel}</span></td>
          <td>${escapeHtml(item.morderNo || item.id)}</td>
          <td class="center">${escapeHtml(formatCoord(item.x))}</td>
          <td class="center">${escapeHtml(formatCoord(item.y))}</td>
          <td class="center">${escapeHtml(formatScalar(item.rotation, 0))}°</td>
        </tr>
      `;
    }).join('');

    ui.dom.workpieceTableBody.querySelectorAll('[data-workpiece-id]').forEach((row) => {
      row.addEventListener('click', () => {
        if (editor().selectPart(row.getAttribute('data-workpiece-id'))) {
          renderAll();
        }
      });
    });
  };

  function renderAddPartPicker() {
    const state = getState();
    const selected = getSelectedAddPart();
    ui.dom.addPartPicker.classList.toggle('open', ui.partPickerOpen);
    ui.dom.addPartPickerBtn.setAttribute('aria-expanded', ui.partPickerOpen ? 'true' : 'false');

    if (!selected) {
      ui.dom.addPartCurrentThumb.className = 'part-thumb large is-empty';
      ui.dom.addPartCurrentName.textContent = '暂无工件';
      ui.dom.addPartCurrentMeta.textContent = '无未排工件';
      ui.dom.addPartOptions.innerHTML = '<div class="part-option empty">当前没有可添加工件</div>';
      setDisabled(ui.dom.addPartBtn, true);
      return;
    }

    const selectedQty = Math.max(0, Math.floor(Number(selected.quantity) || 1));
    const currentVariant = getThumbVariant(selected.id || selected.name);
    ui.dom.addPartCurrentThumb.className = `part-thumb large ${currentVariant.tone} ${currentVariant.shape}`;
    ui.dom.addPartCurrentName.textContent = getPartDisplayName(selected);
    ui.dom.addPartCurrentMeta.textContent = `剩余 ${selectedQty} · 序号 ${selected.seq} · ${formatPartSize(selected)}`;
    setDisabled(ui.dom.addPartBtn, state.unplacedParts.length === 0);
    ui.dom.addPartOptions.innerHTML = state.unplacedParts.map((item) => {
      const variant = getThumbVariant(item.id || item.name);
      const activeClass = item.id === selected.id ? ' selected' : '';
      const qty = Math.max(0, Math.floor(Number(item.quantity) || 1));
      return `
        <button class="part-option${activeClass}" type="button" data-part-id="${escapeHtml(item.id)}">
          <span class="part-thumb ${variant.tone} ${variant.shape}" aria-hidden="true"></span>
          <span class="part-option-text">
            <strong>${escapeHtml(getPartDisplayName(item))}</strong>
            <small>剩余 ${escapeHtml(String(qty))} · 序号 ${escapeHtml(String(item.seq))} · ${escapeHtml(formatPartSize(item))}</small>
          </span>
        </button>
      `;
    }).join('');

    ui.dom.addPartOptions.querySelectorAll('[data-part-id]').forEach((option) => {
      option.addEventListener('click', () => {
        editor().setSelectedAddPart(option.getAttribute('data-part-id'));
        ui.partPickerOpen = false;
        renderAddPartPicker();
      });
    });
  }

  let renderSceneFrame = null;
  let renderSceneQueued = false;

  const renderScene = () => {
    renderSceneQueued = true;
    if (renderSceneFrame != null) {
      return;
    }
    renderSceneFrame = global.requestAnimationFrame(() => {
      renderSceneFrame = null;
      if (!renderSceneQueued) {
        return;
      }
      renderSceneQueued = false;
      if (isEditMode()) {
        const ready = ensureCanvasSize();
        if (ready) {
          editor().render(getState(), ui.dom.editorCanvas);
        }
      }
      renderInteractionMode();
      if (isEditMode()) {
        renderMeasurement();
      }
      syncMeta();
    });
  };

  const renderAll = () => {
    renderSheetTypeSelect();
    renderSheetTable();
    renderWorkpieceTable();
    renderViewMode();
    updateToolbarFields();
    renderAddPartPicker();
    renderCommandState();
    renderScene();
  };

  const importPayload = (payload) => {
    editor().loadResult(payload);
    ui.needsViewportFit = true;
    ui.baseZoom = null;
    ui.partPickerOpen = false;
    clearMeasurement();
    renderAll();
  };

  const commitMeasurementPoint = (point) => {
    if (!ui.measurement.firstPoint || ui.measurement.secondPoint) {
      ui.measurement.firstPoint = point;
      ui.measurement.secondPoint = null;
    } else {
      ui.measurement.secondPoint = point;
    }
    ui.measurement.hoverPoint = null;
    renderMeasurement();
    syncMeta();
  };

  const toggleMeasurement = () => {
    if (!isEditMode()) {
      editor().setInteractionMode('edit');
    }
    if (ui.measurement.active) {
      ui.measurement.active = false;
      if (ui.measurement.firstPoint && !ui.measurement.secondPoint) {
        ui.measurement.firstPoint = null;
        ui.measurement.hoverPoint = null;
      }
    } else {
      ui.measurement.active = true;
      ui.partPickerOpen = false;
    }
    renderAll();
  };

  const hitTestPart = (point) => {
    const state = getState();
    return [...state.parts].reverse().find((part) => {
      if (typeof editor().isPointInPart === 'function') {
        return editor().isPointInPart(state, part, point);
      }
      return point.x >= part.x && point.y >= part.y && point.x <= part.x + part.width && point.y <= part.y + part.height;
    }) || null;
  };

  const handlePartDragStart = (event, part, point) => {
    editor().selectPart(part.id);
    editor().checkpointHistory();
    ui.drag = {
      type: 'part',
      partId: part.id,
      lastPoint: point,
    };
    renderAll();
    if (typeof ui.dom.editorCanvas.setPointerCapture === 'function' && event.pointerId != null) {
      try {
        ui.dom.editorCanvas.setPointerCapture(event.pointerId);
      } catch {
        /* ignore pointer capture failures */
      }
    }
  };

  const handlePanStart = (event) => {
    ui.drag = {
      type: 'pan',
      startClientX: event.clientX,
      startClientY: event.clientY,
      originOffsetX: getState().viewport.offsetX,
      originOffsetY: getState().viewport.offsetY,
    };
    ui.dom.editorStage.classList.add('panning');
  };

  const handlePointerDown = (event) => {
    if (ui.measurement.active) {
      const point = getBoardPointFromClient(event);
      if (point) {
        event.preventDefault();
        commitMeasurementPoint(point);
      }
      return;
    }

    if (!isEditMode()) {
      return;
    }

    const point = getBoardPointFromClient(event);
    const part = point ? hitTestPart(point) : null;
    if (part && point) {
      handlePartDragStart(event, part, point);
      return;
    }
    handlePanStart(event);
  };

  const handlePointerMove = (event) => {
    if (ui.measurement.active && !ui.drag && ui.measurement.firstPoint && !ui.measurement.secondPoint) {
      ui.measurement.hoverPoint = getBoardPointFromClient(event);
      renderMeasurement();
      syncMeta();
    }

    if (!ui.drag) {
      return;
    }

    if (ui.drag.type === 'part') {
      const point = getBoardPointFromClient(event, true);
      if (!point) {
        return;
      }
      const dx = point.x - ui.drag.lastPoint.x;
      const dy = point.y - ui.drag.lastPoint.y;
      if (dx || dy) {
        editor().movePart(ui.drag.partId, dx, dy, { recordHistory: false, moveOffsetX: dx, moveOffsetY: dy });
        ui.drag.lastPoint = point;
        renderWorkpieceTable();
        updateToolbarFields();
        renderScene();
      }
      return;
    }

    if (ui.drag.type === 'pan') {
      const deltaX = event.clientX - ui.drag.startClientX;
      const deltaY = event.clientY - ui.drag.startClientY;
      editor().updateViewport({
        offsetX: ui.drag.originOffsetX + deltaX,
        offsetY: ui.drag.originOffsetY + deltaY,
      });
      renderScene();
    }
  };

  const endDrag = () => {
    ui.drag = null;
    ui.dom.editorStage.classList.remove('panning');
  };

  const handleWheel = (event) => {
    if (!isEditMode()) {
      return;
    }
    event.preventDefault();
    const rect = getCanvasClientRect();
    const state = getState();
    if (!rect || state.board.width <= 0 || state.board.height <= 0) {
      return;
    }
    const previousZoom = state.viewport.zoom || 1;
    const factor = event.deltaY < 0 ? 1.12 : 0.9;
    const nextZoom = Math.max(0.05, Math.min(8, previousZoom * factor));
    const localX = event.clientX - rect.left;
    const localY = event.clientY - rect.top;
    const worldX = (localX - state.viewport.offsetX) / previousZoom;
    const worldY = state.board.height - ((localY - state.viewport.offsetY) / previousZoom);
    editor().updateViewport({
      zoom: nextZoom,
      offsetX: localX - worldX * nextZoom,
      offsetY: localY - (state.board.height - worldY) * nextZoom,
    });
    renderScene();
  };

  const handleKeydown = (event) => {
    if (event.key === 'Escape') {
      if (ui.partPickerOpen) {
        togglePartPicker(false);
      }
      if (ui.measurement.active || ui.measurement.firstPoint || ui.measurement.secondPoint) {
        clearMeasurement();
        renderMeasurement();
        syncMeta();
      }
      return;
    }

    const activeTag = global.document.activeElement?.tagName;
    if (activeTag === 'INPUT' || activeTag === 'SELECT' || activeTag === 'TEXTAREA') {
      return;
    }

    if (!isEditMode()) {
      return;
    }

    if ((event.ctrlKey || event.metaKey) && event.key.toLowerCase() === 'z') {
      event.preventDefault();
      if (event.shiftKey) {
        if (editor().redo()) {
          renderAll();
        }
      } else if (editor().undo()) {
        renderAll();
      }
      return;
    }

    const selected = getSelectedPart();
    if (!selected) {
      return;
    }

    if (event.key === 'Delete') {
      event.preventDefault();
      if (editor().deletePart(selected.id)) {
        renderAll();
      }
      return;
    }

    if (event.key.toLowerCase() === 'r') {
      event.preventDefault();
      if (editor().rotatePart(selected.id)) {
        renderAll();
      }
      return;
    }

    const keyMap = {
      ArrowLeft: { x: -4, y: 0 },
      ArrowRight: { x: 4, y: 0 },
      ArrowUp: { x: 0, y: 4 },
      ArrowDown: { x: 0, y: -4 },
    };
    const delta = keyMap[event.key];
    if (!delta) {
      return;
    }
    event.preventDefault();
    if (editor().movePart(selected.id, delta.x, delta.y, { moveOffsetX: delta.x, moveOffsetY: delta.y })) {
      renderAll();
    }
  };

  const addDraftSheet = () => {
    if (editor().addDraftSheet(ui.dom.sheetTypeSelect.value)) {
      ui.needsViewportFit = true;
      ui.partPickerOpen = false;
      clearMeasurement();
      renderAll();
    }
  };

  const addSelectedPart = () => {
    if (!isEditMode()) {
      editor().setInteractionMode('edit');
    }
    const ok = editor().addPartToActiveSheet();
    const feedback = getState().lastActionFeedback;
    if (!ok) {
      showEditorNotice(feedback?.message || '添加工件失败', 'error');
    } else {
      showEditorNotice(feedback?.message || '', feedback?.ok ? 'success' : 'info');
    }
    renderAll();
  };

  const applyOffsetMove = () => {
    if (!isEditMode()) {
      return;
    }
    const selected = getSelectedPart();
    if (!selected) {
      return;
    }
    const deltaX = Number(ui.dom.moveXInput.value);
    const deltaY = Number(ui.dom.moveYInput.value);
    if (Number.isNaN(deltaX) || Number.isNaN(deltaY)) {
      return;
    }
    if (editor().movePart(selected.id, deltaX, deltaY, { moveOffsetX: deltaX, moveOffsetY: deltaY })) {
      renderAll();
    }
  };

  const applyExactRotate = () => {
    if (!isEditMode()) {
      return;
    }
    const selected = getSelectedPart();
    if (!selected) {
      return;
    }
    const angle = Number(ui.dom.rotateInput.value);
    if (Number.isNaN(angle)) {
      return;
    }
    if (editor().setPartRotation(selected.id, angle)) {
      renderAll();
    }
  };

  const finishEditing = () => {
    editor().commitChanges();
    const payload = typeof editor().exportResult === 'function' ? editor().exportResult(getState()) : null;
    postBridgeMessage({
      type: 'result-editor:complete',
      taskId: getState().taskId || null,
      finishedAt: new Date().toISOString(),
      payload,
    });
  };

  const postBridgeMessage = (message) => {
    const targets = [];
    if (global.opener && !global.opener.closed) {
      targets.push(global.opener);
    }
    if (global.parent && global.parent !== global) {
      targets.push(global.parent);
    }
    targets.forEach((target) => {
      try {
        target.postMessage(message, '*');
      } catch {
        /* ignore bridge failures */
      }
    });
  };

  const postReady = () => {
    postBridgeMessage({ type: 'result-editor:ready' });
  };

  const handleMessage = (event) => {
    const data = event.data;
    if (!data || typeof data !== 'object') {
      return;
    }
    if (data.type === 'result-editor:load') {
      importPayload(data.payload);
      if (event.source && typeof event.source.postMessage === 'function') {
        event.source.postMessage({ type: 'result-editor:loaded', taskId: getState().taskId || null }, '*');
      }
    }
  };

  const bindInteractions = () => {
    ui.dom.addSheetBtn.addEventListener('click', addDraftSheet);
    ui.dom.addPartPickerBtn.addEventListener('click', (event) => {
      event.stopPropagation();
      togglePartPicker();
    });
    ui.dom.addPartBtn.addEventListener('click', addSelectedPart);
    ui.dom.moveBtn.addEventListener('click', applyOffsetMove);
    ui.dom.rotateBtn.addEventListener('click', applyExactRotate);
    ui.dom.previewModeBtn.addEventListener('click', () => {
      if (isEditMode()) {
        editor().setInteractionMode('preview');
        clearMeasurement();
        ui.partPickerOpen = false;
        renderAll();
      }
    });
    ui.dom.editModeBtn.addEventListener('click', () => {
      if (!isEditMode()) {
        editor().setInteractionMode('edit');
        renderAll();
      }
    });
    ui.dom.backViewBtn.addEventListener('click', () => {
      const nextSide = getState().viewSide === 'back' ? 'front' : 'back';
      if (editor().setViewSide(nextSide)) {
        clearMeasurement();
        renderAll();
      }
    });
    ui.dom.measureBtn.addEventListener('click', toggleMeasurement);
    ui.dom.clearMeasureBtn.addEventListener('click', () => {
      clearMeasurement();
      renderMeasurement();
      syncMeta();
    });
    ui.dom.undoBtn.addEventListener('click', () => {
      if (editor().undo()) {
        renderAll();
      }
    });
    ui.dom.redoBtn.addEventListener('click', () => {
      if (editor().redo()) {
        renderAll();
      }
    });
    ui.dom.applyBtn.addEventListener('click', () => {
      editor().commitChanges();
      renderAll();
    });
    ui.dom.discardBtn.addEventListener('click', () => {
      if (editor().discardChanges()) {
        clearMeasurement();
        renderAll();
      }
    });
    ui.dom.finishBtn.addEventListener('click', finishEditing);

    ui.dom.editorCanvas.addEventListener('pointerdown', handlePointerDown);
    ui.dom.editorCanvas.addEventListener('wheel', handleWheel, { passive: false });

    global.addEventListener('pointermove', handlePointerMove);
    global.addEventListener('pointerup', endDrag);
    global.addEventListener('pointercancel', endDrag);
    global.addEventListener('pointerdown', (event) => {
      if (!ui.dom.addPartPicker.contains(event.target)) {
        togglePartPicker(false);
      }
    });
    global.addEventListener('keydown', handleKeydown);
    global.addEventListener('resize', () => {
      ui.needsViewportFit = true;
      renderAll();
    });
  };

  const boot = () => {
    if (!global.ResultEditor || typeof global.ResultEditor.loadResult !== 'function' || typeof global.ResultEditor.render !== 'function') {
      return;
    }
    cacheDom();
    bindInteractions();
    global.addEventListener('message', handleMessage);
    postReady();

    if (global.__RESULT_EDITOR_INITIAL_RESULT__) {
      importPayload(global.__RESULT_EDITOR_INITIAL_RESULT__);
      return;
    }

    renderAll();
  };

  if (global.document.readyState === 'loading') {
    global.document.addEventListener('DOMContentLoaded', boot, { once: true });
  } else {
    boot();
  }

  global.ResultEditor = global.ResultEditor || {};
  global.ResultEditor.renderAll = renderAll;
  global.ResultEditor.importPayload = importPayload;
})(globalThis);
