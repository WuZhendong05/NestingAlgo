(function (global) {
  const clone = (value) => {
    if (value instanceof Map) {
      return new Map(Array.from(value.entries(), ([key, entry]) => [key, clone(entry)]));
    }
    if (Array.isArray(value)) {
      return value.map((item) => clone(item));
    }
    if (value && typeof value === 'object') {
      const copy = {};
      for (const [key, entry] of Object.entries(value)) {
        copy[key] = clone(entry);
      }
      return copy;
    }
    return value;
  };

  const toNumber = (value, fallback = 0) => {
    const numeric = Number(value);
    return Number.isFinite(numeric) ? numeric : fallback;
  };

  const normalizeRotation = (value) => {
    const rotation = toNumber(value, 0) % 360;
    return rotation > 180 ? rotation - 360 : rotation;
  };

  const normalizeGeometryRotation = (value) => {
    const rotation = toNumber(value, 0) % 360;
    return rotation < 0 ? rotation + 360 : rotation;
  };

  const normalizeContourKey = (value, fallback = null) => {
    if (value === undefined || value === null) {
      return fallback;
    }
    const normalized = String(value).trim();
    return normalized || fallback;
  };

  const normalizeInteractionMode = (value) => (String(value || '').toLowerCase() === 'edit' ? 'edit' : 'preview');

  const normalizeViewSide = (value) => (String(value || '').toLowerCase() === 'back' ? 'back' : 'front');

  const formatSheetDatePart = (date) => {
    const year = String(date.getFullYear() % 100).padStart(2, '0');
    const month = String(date.getMonth() + 1).padStart(2, '0');
    const day = String(date.getDate()).padStart(2, '0');
    return `${year}${month}${day}`;
  };

  const makeGeneratedSheetId = (() => {
    let lastDatePart = '';
    let lastTimestampNs = 0n;
    return () => {
      const now = new Date();
      const datePart = formatSheetDatePart(now);
      if (datePart !== lastDatePart) {
        lastDatePart = datePart;
        lastTimestampNs = 0n;
      }
      const midnight = new Date(now);
      midnight.setHours(0, 0, 0, 0);
      let timestampNs = BigInt(now.getTime() - midnight.getTime()) * 1000000n;
      if (global.performance && typeof global.performance.now === 'function') {
        const fractionalMs = global.performance.now() % 1;
        timestampNs += BigInt(Math.floor(fractionalMs * 1000000));
      }
      if (timestampNs <= lastTimestampNs) {
        timestampNs = lastTimestampNs + 1n;
      }
      lastTimestampNs = timestampNs;
      return `PB${datePart}${timestampNs.toString()}`;
    };
  })();

  const resolvePartBoundingBox = (part, contourLookup = null) => {
    if (part?.boundingBox && typeof part.boundingBox === 'object') {
      return part.boundingBox;
    }
    if (part?.raw?.boundingBox && typeof part.raw.boundingBox === 'object') {
      return part.raw.boundingBox;
    }
    const contourId = normalizeContourKey(part?.contourId ?? part?.contour_id ?? part?.raw?.contourId ?? part?.raw?.contour_id);
    if (!contourId || !contourLookup?.get) {
      return null;
    }
    const contour = contourLookup.get(contourId);
    return contour?.boundingBox && typeof contour.boundingBox === 'object' ? contour.boundingBox : null;
  };
  const computeRotatedBoundsFromDatum = (part, rotation, contourLookup = null) => {
    const boundingBox = resolvePartBoundingBox(part, contourLookup);
    const baseWidth = Math.max(0, toNumber(
      part?.baseWidth
      ?? part?.width
      ?? part?.widthMm
      ?? boundingBox?.width,
      0
    ));
    const baseHeight = Math.max(0, toNumber(
      part?.baseHeight
      ?? part?.height
      ?? part?.heightMm
      ?? boundingBox?.height,
      0
    ));
    const normalizedRotation = normalizeRotation(rotation);
    const radian = normalizedRotation * Math.PI / 180;
    const cosine = Math.cos(radian);
    const sine = Math.sin(radian);
    const corners = [
      { x: 0, y: 0 },
      { x: baseWidth, y: 0 },
      { x: baseWidth, y: baseHeight },
      { x: 0, y: baseHeight },
    ].map((point) => ({
      x: point.x * cosine - point.y * sine,
      y: point.x * sine + point.y * cosine,
    }));
    const xs = corners.map((point) => point.x);
    const ys = corners.map((point) => point.y);
    const minX = Math.min(...xs, 0);
    const maxX = Math.max(...xs, 0);
    const minY = Math.min(...ys, 0);
    const maxY = Math.max(...ys, 0);
    return {
      minX: Math.round(minX * 1000000) / 1000000,
      minY: Math.round(minY * 1000000) / 1000000,
      maxX: Math.round(maxX * 1000000) / 1000000,
      maxY: Math.round(maxY * 1000000) / 1000000,
      width: Math.round((maxX - minX) * 1000000) / 1000000,
      height: Math.round((maxY - minY) * 1000000) / 1000000,
      baseWidth,
      baseHeight,
    };
  };
  const computePlacementBounds = (part, rotation, side = state.viewSide) => {
    const fallback = computeRotatedBoundsFromDatum(part, rotation, state.contours);
    const resolveGeometry = global.ResultEditor?.resolveContourGeometry;
    if (typeof resolveGeometry !== 'function') {
      return fallback;
    }
    const previousSide = state.viewSide;
    const pose = getRawPose(part, side);
    try {
      state.viewSide = normalizeViewSide(side);
      const geometryPart = {
        ...part,
        x: toNumber(pose?.x ?? part.x, 0),
        y: toNumber(pose?.y ?? part.y, 0),
        rotation: normalizeGeometryRotation(pose?.rotation ?? rotation),
      };
      const geometry = resolveGeometry(state, geometryPart);
      if (!geometry?.bounds) {
        return fallback;
      }
      return {
        minX: geometry.bounds.minX - geometryPart.x,
        minY: geometry.bounds.minY - geometryPart.y,
        maxX: geometry.bounds.maxX - geometryPart.x,
        maxY: geometry.bounds.maxY - geometryPart.y,
        width: geometry.bounds.width,
        height: geometry.bounds.height,
        baseWidth: fallback.baseWidth,
        baseHeight: fallback.baseHeight,
      };
    } catch {
      return fallback;
    } finally {
      state.viewSide = previousSide;
    }
  };

  const createViewport = () => ({
    zoom: 1,
    offsetX: 0,
    offsetY: 0,
    devicePixelRatio: global.devicePixelRatio || 1,
    canvasWidth: 960,
    canvasHeight: 640,
  });

  const createState = () => ({
    taskId: null,
    taskStatus: null,
    sourceRequestHash: null,
    partGap: 0,
    activeSheetId: null,
    sheets: new Map(),
    sheetTemplates: [],
    contours: new Map(),
    failurePool: new Map(),
    manualEditPool: new Map(),
    interactionMode: 'preview',
    viewSide: 'front',
    board: { width: 0, height: 0 },
    parts: [],
    unplacedParts: [],
    selection: { type: null, id: null },
    selectedPartId: null,
    selectedAddPartId: null,
    viewport: createViewport(),
    dragState: null,
    history: [],
    redoStack: [],
    appliedSnapshot: null,
    lastActionFeedback: null,
  });

  const state = createState();

  const snapshot = () => clone({
    taskId: state.taskId,
    taskStatus: state.taskStatus,
    sourceRequestHash: state.sourceRequestHash,
    partGap: state.partGap,
    activeSheetId: state.activeSheetId,
    sheets: state.sheets,
    sheetTemplates: state.sheetTemplates,
    contours: state.contours,
    failurePool: state.failurePool,
    manualEditPool: state.manualEditPool,
    interactionMode: state.interactionMode,
    viewSide: state.viewSide,
    unplacedParts: state.unplacedParts,
    selection: state.selection,
    selectedPartId: state.selectedPartId,
    selectedAddPartId: state.selectedAddPartId,
    viewport: state.viewport,
  });

  const buildViewportForBoard = (board, viewport = {}) => {
    const width = Math.max(1, toNumber(board?.width, 0));
    const height = Math.max(1, toNumber(board?.height, 0));
    const padding = 32;
    const canvasWidth = Math.max(320, toNumber(viewport.canvasWidth, 960));
    const canvasHeight = Math.max(240, toNumber(viewport.canvasHeight, 640));
    const zoom = Math.min(
      Math.max(0.05, (canvasWidth - padding * 2) / width),
      Math.max(0.05, (canvasHeight - padding * 2) / height)
    );
    const contentWidth = width * zoom;
    const contentHeight = height * zoom;
    return {
      ...createViewport(),
      ...clone(viewport),
      zoom,
      offsetX: Math.max(padding, (canvasWidth - contentWidth) / 2),
      offsetY: Math.max(padding, (canvasHeight - contentHeight) / 2),
    };
  };

  const restore = (entry) => {
    state.taskId = entry.taskId;
    state.taskStatus = entry.taskStatus;
    state.sourceRequestHash = entry.sourceRequestHash;
    state.partGap = toNumber(entry.partGap, 0);
    state.activeSheetId = entry.activeSheetId;
    state.sheets = clone(entry.sheets);
    state.sheetTemplates = clone(entry.sheetTemplates || []);
    state.contours = clone(entry.contours);
    state.failurePool = clone(entry.failurePool);
    state.manualEditPool = clone(entry.manualEditPool);
    state.interactionMode = normalizeInteractionMode(entry.interactionMode);
    state.viewSide = normalizeViewSide(entry.viewSide);
    state.unplacedParts = clone(entry.unplacedParts || []);
    state.selection = clone(entry.selection || { type: null, id: null });
    state.selectedPartId = entry.selectedPartId;
    state.selectedAddPartId = entry.selectedAddPartId;
    state.viewport = { ...createViewport(), ...clone(entry.viewport || {}) };
    syncActiveSheetViews({ fitViewport: false });
  };

  const pushHistory = () => {
    state.history.push(snapshot());
    if (state.history.length > 40) {
      state.history.shift();
    }
    state.redoStack.length = 0;
  };

  const resetState = () => {
    const next = createState();
    Object.keys(state).forEach((key) => {
      delete state[key];
    });
    Object.assign(state, next);
  };

  const isBusinessResultShape = (value) => Boolean(
    value && typeof value === 'object' && (
      Array.isArray(value.sheets)
      || Array.isArray(value.contours)
      || Array.isArray(value.unplacedParts)
      || Array.isArray(value.manualEditPool)
      || Array.isArray(value.parts)
    )
  );

  const normalizeEditorInput = (input) => {
    const wrapper = input && typeof input === 'object' ? input : {};
    const businessResult = isBusinessResultShape(wrapper.result) ? wrapper.result : wrapper;
    return {
      taskId: wrapper.taskId || businessResult.taskId || null,
      taskStatus: wrapper.taskStatus || wrapper.status || businessResult.taskStatus || businessResult.status || null,
      sourceRequestHash: wrapper.sourceRequestHash || wrapper.requestHash || businessResult.sourceRequestHash || businessResult.requestHash || null,
      sheetTemplates: Array.isArray(wrapper.sheetTemplates)
        ? wrapper.sheetTemplates
        : (Array.isArray(businessResult.sheetTemplates) ? businessResult.sheetTemplates : []),
      result: businessResult,
    };
  };

  const setSelection = (type, id) => {
    state.selection = { type, id };
    state.selectedPartId = type === 'part' ? id : null;
  };

  const getPoseSide = (part, side = state.viewSide) => normalizeViewSide(side);

  const getStoredPose = (part, side = state.viewSide) => {
    const normalizedSide = getPoseSide(part, side);
    const raw = part?.raw && typeof part.raw === 'object' ? part.raw : (part && typeof part === 'object' ? part : {});
    const direct = raw?.[normalizedSide];
    if (direct && typeof direct === 'object') {
      return direct;
    }
    const front = raw?.front;
    if (front && typeof front === 'object') {
      return front;
    }
    return raw;
  };

  const getRawPose = (part, side = state.viewSide) => {
    const normalizedSide = getPoseSide(part, side);
    const pose = getStoredPose(part, normalizedSide);
    return normalizedSide === 'front' ? poseToDisplayPose(part, pose) : pose;
  };

  const ensurePoseObject = (part, side = state.viewSide) => {
    const normalizedSide = getPoseSide(part, side);
    if (!part.raw || typeof part.raw !== 'object') {
      part.raw = {};
    }
    if (!part.raw.front || typeof part.raw.front !== 'object') {
      part.raw.front = {};
    }
    if (!part.raw.back || typeof part.raw.back !== 'object') {
      part.raw.back = {};
    }
    if (!part.raw[normalizedSide] || typeof part.raw[normalizedSide] !== 'object') {
      part.raw[normalizedSide] = {};
    }
    return part.raw[normalizedSide];
  };

  const normalizePartSize = (part, rotation, contourLookup = null) => {
    const bounds = computeRotatedBoundsFromDatum(part, rotation, contourLookup);
    return {
      width: bounds.width,
      height: bounds.height,
      baseWidth: bounds.baseWidth,
      baseHeight: bounds.baseHeight,
    };
  };

  const getPartMargin = (part) => ({
    x: Math.max(0, toNumber(part?.marginX ?? part?.margin_x ?? part?.raw?.marginX ?? part?.raw?.margin_x, 0)),
    y: Math.max(0, toNumber(part?.marginY ?? part?.margin_y ?? part?.raw?.marginY ?? part?.raw?.margin_y, 0)),
  });

  const rotateMargin = (margin, rotation) => {
    const radian = normalizeRotation(rotation) * Math.PI / 180;
    const cosine = Math.cos(radian);
    const sine = Math.sin(radian);
    return {
      x: margin.x * cosine - margin.y * sine,
      y: margin.x * sine + margin.y * cosine,
    };
  };

  const getRotatedPartMargin = (part, rotation) => rotateMargin(getPartMargin(part), rotation);

  const poseToDisplayPose = (part, pose) => {
    const rotation = normalizeRotation(pose?.rotation ?? part?.rotation ?? 0);
    const margin = getRotatedPartMargin(part, rotation);
    return {
      x: toNumber(pose?.x ?? part?.x, 0) + margin.x,
      y: toNumber(pose?.y ?? part?.y, 0) + margin.y,
      rotation,
    };
  };

  const displayToStoredPose = (part, updates = {}) => {
    const rotation = normalizeRotation(updates.rotation ?? part?.raw?.front?.rotation ?? part?.rotation ?? 0);
    const margin = getRotatedPartMargin(part, rotation);
    const stored = {};
    if (updates.rotation !== undefined) {
      stored.rotation = rotation;
    }
    if (updates.x !== undefined || updates.rotation !== undefined) {
      stored.x = toNumber(updates.x ?? part.x, part.x) - margin.x;
    }
    if (updates.y !== undefined || updates.rotation !== undefined) {
      stored.y = toNumber(updates.y ?? part.y, part.y) - margin.y;
    }
    return stored;
  };

  const normalizePart = (part, index, contourLookup = null) => {
    const raw = clone(part || {});
    const rotation = normalizeRotation(raw.rotation ?? raw.front?.rotation ?? 0);
    const contourId = normalizeContourKey(raw.contourId ?? raw.contour_id);
    const size = normalizePartSize({ ...raw, contourId }, rotation, contourLookup);
    const margin = getPartMargin(raw);
    const rotatedMargin = rotateMargin(margin, rotation);
    const storedX = toNumber(raw.x ?? raw.front?.x, 0);
    const storedY = toNumber(raw.y ?? raw.front?.y, 0);
    const x = storedX + rotatedMargin.x;
    const y = storedY + rotatedMargin.y;
    if (!raw.front || typeof raw.front !== 'object') {
      raw.front = {};
    }
    if (!raw.back || typeof raw.back !== 'object') {
      raw.back = {};
    }
    raw.front.x = storedX;
    raw.front.y = storedY;
    raw.front.rotation = rotation;
    if (!raw.boundingBox || typeof raw.boundingBox !== 'object') {
      raw.boundingBox = { width: size.baseWidth, height: size.baseHeight };
    }
    return {
      id: raw.id || `${raw.morder_no || raw.morderNo || 'part'}-${index + 1}`,
      seq: toNumber(
        raw.processing_sequence
        ?? raw.processingSequence
        ?? raw.sortNumber
        ?? raw.sortnumber
        ?? raw.seqNo
        ?? raw.seq
        ?? index + 1,
        index + 1
      ),
      x,
      y,
      width: size.width,
      height: size.height,
      baseWidth: size.baseWidth,
      baseHeight: size.baseHeight,
      rotation,
      contourId,
      marginX: margin.x,
      marginY: margin.y,
      selected: Boolean(raw.selected),
      morderNo: raw.morder_no || raw.morderNo || null,
      model: raw.model || null,
      moveOffsetX: toNumber(raw.moveOffsetX, 0),
      moveOffsetY: toNumber(raw.moveOffsetY, 0),
      raw,
    };
  };

  const buildBackPose = (part, sheet) => {
    const frontPose = getRawPose(part, 'front');
    const frontRotation = normalizeRotation(frontPose.rotation ?? part.rotation ?? 0);
    const sheetHeight = Math.max(0, toNumber(sheet?.height, state.board.height));
    return {
      x: toNumber(frontPose.x ?? part.x, 0),
      y: Math.max(0, sheetHeight - toNumber(frontPose.y ?? part.y, 0)),
      rotation: normalizeRotation(-frontRotation),
    };
  };

  const ensurePartSidePoses = (part, sheet) => {
    const frontPose = ensurePoseObject(part, 'front');
    frontPose.x = toNumber(frontPose.x ?? part.x, 0);
    frontPose.y = toNumber(frontPose.y ?? part.y, 0);
    frontPose.rotation = normalizeRotation(frontPose.rotation ?? part.rotation ?? 0);

    const backPose = ensurePoseObject(part, 'back');
    const hasExplicitBack = Number.isFinite(Number(backPose.x))
      && Number.isFinite(Number(backPose.y))
      && Number.isFinite(Number(backPose.rotation));
    if (!hasExplicitBack) {
      const derivedBack = buildBackPose(part, sheet);
      backPose.x = derivedBack.x;
      backPose.y = derivedBack.y;
      backPose.rotation = derivedBack.rotation;
    } else {
      backPose.x = toNumber(backPose.x, 0);
      backPose.y = toNumber(backPose.y, 0);
      backPose.rotation = normalizeRotation(backPose.rotation);
    }
  };

  const syncPartPoseForSide = (part, sheet, side = state.viewSide) => {
    ensurePartSidePoses(part, sheet);
    const normalizedSide = getPoseSide(part, side);
    const pose = getStoredPose(part, normalizedSide);
    const rotation = normalizeRotation(pose.rotation ?? part.rotation ?? 0);
    const size = normalizePartSize(part, rotation);
    const displayPose = normalizedSide === 'front' ? poseToDisplayPose(part, pose) : pose;
    part.x = toNumber(displayPose.x ?? part.x, 0);
    part.y = toNumber(displayPose.y ?? part.y, 0);
    part.rotation = rotation;
    part.width = size.width;
    part.height = size.height;
    part.baseWidth = size.baseWidth;
    part.baseHeight = size.baseHeight;
  };

  const normalizeUnplacedQuantity = (value) => {
    const quantity = Math.floor(toNumber(value, 1));
    return Number.isFinite(quantity) && quantity >= 0 ? quantity : 1;
  };

  const getUnplacedPartKey = (part) => {
    const morderNo = part?.morderNo || part?.raw?.morder_no || part?.raw?.morderNo || null;
    const contourId = normalizeContourKey(
      part?.contourId ?? part?.raw?.contourId ?? part?.raw?.contour_id
    );
    if (morderNo && contourId) {
      return `${morderNo}:${contourId}`;
    }
    return String(part?.id || '');
  };

  const getUnplacedInstanceTotal = () => state.unplacedParts.reduce(
    (sum, part) => sum + normalizeUnplacedQuantity(part?.quantity),
    0
  );

  const setActionFeedback = (feedback) => {
    if (!feedback) {
      state.lastActionFeedback = null;
      return;
    }
    state.lastActionFeedback = {
      ...feedback,
      at: feedback.at ?? Date.now(),
    };
  };

  const normalizeUnplacedPart = (part, index, contourLookup = null) => {
    const normalized = normalizePart(part, index, contourLookup);
    const raw = normalized.raw || {};
    const quantity = normalizeUnplacedQuantity(part?.quantity ?? raw.quantity);
    const failureReason = part?.failureReason || raw.failureReason || raw.failure_reason || null;
    const stableId = (normalized.morderNo && normalized.contourId)
      ? `${normalized.morderNo}:${normalized.contourId}`
      : normalized.id;
    return {
      id: part?.id || raw.id || stableId,
      seq: normalized.seq,
      name: normalized.morderNo || raw.name || normalized.id,
      width: normalized.width,
      height: normalized.height,
      baseWidth: normalized.baseWidth,
      baseHeight: normalized.baseHeight,
      contourId: normalized.contourId,
      morderNo: normalized.morderNo,
      model: normalized.model,
      quantity,
      returnedSortNumbers: clone(part?.returnedSortNumbers || []),
      failureReason,
      raw,
    };
  };

  const normalizeMargin = (value) => Math.max(0, toNumber(value, 0));

  const normalizeSheetStatus = (value, hasParts = false) => {
    const text = String(value || '').trim();
    if (!text) {
      return hasParts ? '已经完成' : '草稿';
    }
    if (['已完成', '已经完成', '待编辑', '完成'].includes(text)) {
      return hasParts ? '已经完成' : '草稿';
    }
    if (['草稿', '待新增'].includes(text)) {
      return '草稿';
    }
    return text;
  };

  const buildSheetStatus = (sheet) => {
    const hasParts = Array.isArray(sheet.parts) && sheet.parts.length > 0;
    return normalizeSheetStatus(sheet.status, hasParts);
  };

  const makeSheetId = (sheet) => sheet.sheetNo || sheet.sheet_no || sheet.sheetId || sheet.id || makeGeneratedSheetId();

  const resolveSheetDimensions = (sheet) => {
    if (sheet?.length != null) {
      return {
        width: Math.max(0, toNumber(sheet.length ?? sheet.width ?? sheet.board?.width, 0)),
        height: Math.max(0, toNumber(sheet.width ?? sheet.height ?? sheet.board?.height, 0)),
        thickness: Math.max(0, toNumber(sheet.thickness ?? sheet.height, 0)),
      };
    }
    return {
      width: Math.max(0, toNumber(sheet?.width ?? sheet?.board?.width, 0)),
      height: Math.max(0, toNumber(sheet?.height ?? sheet?.board?.height, 0)),
      thickness: Math.max(0, toNumber(sheet?.thickness, 0)),
    };
  };

  const normalizeSheetTemplate = (template, fallbackPartGap = 0) => ({
    type: String(template?.type ?? template?.sizeType ?? template?.sheetType ?? '').trim(),
    width: resolveSheetDimensions(template).width,
    height: resolveSheetDimensions(template).height,
    thickness: resolveSheetDimensions(template).thickness,
    material: template?.material || template?.materialCode || null,
    partGap: Math.max(0, toNumber(template?.partGap ?? template?.partSpacing ?? template?.gap ?? fallbackPartGap, 0)),
    marginTop: normalizeMargin(template?.marginTop ?? template?.board?.marginTop),
    marginBottom: normalizeMargin(template?.marginBottom ?? template?.board?.marginBottom),
    marginLeft: normalizeMargin(template?.marginLeft ?? template?.board?.marginLeft),
    marginRight: normalizeMargin(template?.marginRight ?? template?.board?.marginRight),
  });

  const buildSheetTemplatesFromSheets = (sheets) => sheets.reduce((templates, sheet) => {
    const key = JSON.stringify([
      sheet.sizeType,
      sheet.width,
      sheet.height,
      sheet.thickness,
      sheet.material,
      sheet.partGap,
      sheet.marginTop,
      sheet.marginBottom,
      sheet.marginLeft,
      sheet.marginRight,
    ]);
    if (!templates.some((item) => item.key === key)) {
      templates.push({
        key,
        type: sheet.sizeType || '',
        width: sheet.width,
        height: sheet.height,
        thickness: sheet.thickness,
        material: sheet.material,
        partGap: sheet.partGap,
        marginTop: sheet.marginTop,
        marginBottom: sheet.marginBottom,
        marginLeft: sheet.marginLeft,
        marginRight: sheet.marginRight,
      });
    }
    return templates;
  }, []).map(({ key, ...template }) => template);

  const buildSheetTemplates = (explicitTemplates, sheets, fallbackPartGap = 0) => {
    const normalizedExplicit = Array.isArray(explicitTemplates)
      ? explicitTemplates
        .map((template) => normalizeSheetTemplate(template, fallbackPartGap))
        .filter((template) => template.type || template.width > 0 || template.height > 0)
      : [];
    if (normalizedExplicit.length > 0) {
      const seen = new Set();
      return normalizedExplicit.filter((template) => {
        const key = JSON.stringify([
          template.type,
          template.width,
          template.height,
          template.thickness,
          template.material,
          template.partGap,
          template.marginTop,
          template.marginBottom,
          template.marginLeft,
          template.marginRight,
        ]);
        if (seen.has(key)) {
          return false;
        }
        seen.add(key);
        return true;
      });
    }
    return buildSheetTemplatesFromSheets(sheets);
  };

  const normalizeSheet = (sheet, index, fallbackPartGap, contourLookup = null) => {
    const rawSheet = clone(sheet);
    delete rawSheet.frontPreviewSvg;
    delete rawSheet.backPreviewSvg;
    const dimensions = resolveSheetDimensions(sheet);
    const utilization = toNumber(sheet.utilization, 0);
    const packageUtilizationRate = toNumber(sheet.packageUtilizationRate, 0);
    const normalizedSheet = {
      sheetId: makeSheetId(sheet, index),
      sheetNo: sheet.sheetNo || sheet.sheet_no || makeSheetId(sheet, index),
      seqNo: toNumber(sheet.seqNo ?? index + 1, index + 1),
      sizeType: sheet.sizeType || sheet.type || sheet.sheetType || null,
      material: sheet.material || sheet.materialCode || null,
      materialCode: sheet.materialCode || sheet.material || null,
      width: dimensions.width,
      height: dimensions.height,
      thickness: dimensions.thickness,
      marginTop: normalizeMargin(sheet.marginTop ?? sheet.board?.marginTop),
      marginBottom: normalizeMargin(sheet.marginBottom ?? sheet.board?.marginBottom),
      marginLeft: normalizeMargin(sheet.marginLeft ?? sheet.board?.marginLeft),
      marginRight: normalizeMargin(sheet.marginRight ?? sheet.board?.marginRight),
      partGap: Math.max(0, toNumber(sheet.partGap ?? sheet.partSpacing ?? sheet.gap ?? fallbackPartGap, 0)),
      utilization,
      packageUtilizationRate,
      frontPreviewSvg: '',
      backPreviewSvg: '',
      status: buildSheetStatus(sheet),
      parts: Array.isArray(sheet.parts) ? sheet.parts.map((part, partIndex) => normalizePart(part, partIndex, contourLookup)) : [],
      raw: rawSheet,
    };
    normalizedSheet.parts.forEach((part) => syncPartPoseForSide(part, normalizedSheet, 'front'));
    return normalizedSheet;
  };

  const syncSelectedAddPart = () => {
    if (state.unplacedParts.some((item) => item.id === state.selectedAddPartId)) {
      return;
    }
    state.selectedAddPartId = state.unplacedParts[0] ? state.unplacedParts[0].id : null;
  };

  function syncActiveSheetViews(options = {}) {
    const activeSheet = state.activeSheetId ? state.sheets.get(state.activeSheetId) : null;
    if (activeSheet) {
      activeSheet.parts.forEach((part) => syncPartPoseForSide(part, activeSheet, state.viewSide));
      state.board = { width: activeSheet.width, height: activeSheet.height };
      state.parts = activeSheet.parts;
      if (options.fitViewport) {
        state.viewport = buildViewportForBoard(state.board, state.viewport);
      }
      if (!activeSheet.parts.some((part) => part.id === state.selectedPartId)) {
        const firstPart = activeSheet.parts[0] || null;
        setSelection(firstPart ? 'part' : null, firstPart ? firstPart.id : null);
      }
    } else {
      state.board = { width: 0, height: 0 };
      state.parts = [];
      setSelection(null, null);
    }
    syncSelectedAddPart();
  }

  const getActiveSheet = () => {
    if (!state.activeSheetId) {
      return null;
    }
    return state.sheets.get(state.activeSheetId) || null;
  };

  const getSheetUsableArea = (sheet) => {
    if (!sheet) {
      return {
        x: 0,
        y: 0,
        width: 0,
        height: 0,
        maxX: 0,
        maxY: 0,
      };
    }
    const width = Math.max(0, toNumber(sheet.width, 0));
    const height = Math.max(0, toNumber(sheet.height, 0));
    const marginLeft = normalizeMargin(sheet.marginLeft ?? sheet.raw?.marginLeft);
    const marginRight = normalizeMargin(sheet.marginRight ?? sheet.raw?.marginRight);
    const marginTop = normalizeMargin(sheet.marginTop ?? sheet.raw?.marginTop);
    const marginBottom = normalizeMargin(sheet.marginBottom ?? sheet.raw?.marginBottom);
    const usableWidth = Math.max(0, width - marginLeft - marginRight);
    const usableHeight = Math.max(0, height - marginTop - marginBottom);
    return {
      x: marginLeft,
      y: marginBottom,
      width: usableWidth,
      height: usableHeight,
      maxX: marginLeft + usableWidth,
      maxY: marginBottom + usableHeight,
    };
  };

  const findPartLocation = (partId) => {
    const active = getActiveSheet();
    const localIndex = active ? active.parts.findIndex(part => part.id === partId) : -1;
    if (localIndex >= 0) {
      return { sheetId: active.sheetId, sheet: active, index: localIndex, part: active.parts[localIndex] };
    }
    for (const [sheetId, sheet] of state.sheets.entries()) {
      const index = sheet.parts.findIndex((item) => item.id === partId);
      if (index !== -1) {
        return { sheetId, sheet, index, part: sheet.parts[index] };
      }
    }
    return null;
  };

  const canPartFitSheet = (part, sheet) => {
    const usableArea = getSheetUsableArea(sheet);
    const width = Math.max(0, toNumber(part?.width, 0));
    const height = Math.max(0, toNumber(part?.height, 0));
    return width <= usableArea.width && height <= usableArea.height;
  };
  const clampPartInsideSheet = (part, sheet, side = state.viewSide) => {
    if (!part || !sheet) {
      return false;
    }
    const usableArea = getSheetUsableArea(sheet);
    const rotation = normalizeRotation(part.rotation ?? getRawPose(part, side)?.rotation ?? 0);
    const bounds = computePlacementBounds(part, rotation, side);
    if (bounds.width > usableArea.width || bounds.height > usableArea.height) {
      return false;
    }
    const minX = usableArea.x - bounds.minX;
    const maxX = usableArea.maxX - bounds.maxX;
    const minY = usableArea.y - bounds.minY;
    const maxY = usableArea.maxY - bounds.maxY;
    part.x = Math.max(minX, Math.min(Math.max(minX, maxX), toNumber(part.x, 0)));
    part.y = Math.max(minY, Math.min(Math.max(minY, maxY), toNumber(part.y, 0)));
    const pose = ensurePoseObject(part, side);
    const storedPose = side === 'front' ? displayToStoredPose(part, { x: part.x, y: part.y }) : { x: part.x, y: part.y };
    pose.x = storedPose.x;
    pose.y = storedPose.y;
    return true;
  };

  const applyPartPose = (part, updates = {}, side = state.viewSide, sheet = null) => {
    const normalizedSide = getPoseSide(part, side);
    const pose = ensurePoseObject(part, normalizedSide);
    const storedUpdates = normalizedSide === 'front' ? displayToStoredPose(part, updates) : updates;
    if (storedUpdates.rotation !== undefined) {
      pose.rotation = normalizeRotation(storedUpdates.rotation);
    }
    if (storedUpdates.x !== undefined) {
      pose.x = toNumber(storedUpdates.x, part.x);
    }
    if (storedUpdates.y !== undefined) {
      pose.y = toNumber(storedUpdates.y, part.y);
    }
    if (updates.moveOffsetX !== undefined) {
      part.moveOffsetX = toNumber(updates.moveOffsetX, part.moveOffsetX);
    }
    if (updates.moveOffsetY !== undefined) {
      part.moveOffsetY = toNumber(updates.moveOffsetY, part.moveOffsetY);
    }
    ensurePartSidePoses(part, sheet);
    syncPartPoseForSide(part, sheet, normalizedSide);
  };

  const applyMutation = (mutator, options = {}) => {
    if (options.recordHistory !== false) {
      pushHistory();
    }
    mutator();
    syncActiveSheetViews({ fitViewport: false });
    return true;
  };

  const getPreviewRowTolerance = (boardWidth, boardHeight, rowHeight, entryHeight) => {
    const boardShortest = Math.max(1, Math.min(boardWidth, boardHeight));
    return Math.max(1, boardShortest * 0.01, Math.min(Math.max(1, rowHeight), Math.max(1, entryHeight)) * 0.5);
  };

  const orderSheetParts = (sheet) => {
    const entries = sheet.parts.map((part) => {
      const pose = getRawPose(part, 'front');
      const bounds = computePlacementBounds(part, pose.rotation, 'front');
      return {
        part,
        bounds: { minX: pose.x + bounds.minX, minY: pose.y + bounds.minY, height: bounds.height },
        processingSequence: part.seq,
        sortNumber: Math.round(toNumber(part?.raw?.sortnumber ?? part?.raw?.sortNumber, 0)),
        morderNo: part.morderNo || '',
      };
    });

    const comparePosition = (left, right, primary, secondary) => {
      for (const axis of [primary, secondary]) {
        const difference = left.bounds[axis] - right.bounds[axis];
        if (Math.abs(difference) > 1e-9) return difference;
      }
      return left.processingSequence - right.processingSequence ||
        left.sortNumber - right.sortNumber || left.morderNo.localeCompare(right.morderNo);
    };
    entries.sort((left, right) => comparePosition(left, right, 'minY', 'minX'));

    const groups = new Map();
    let rowStart = 0;
    while (rowStart < entries.length) {
      let rowEnd = rowStart + 1;
      const rowBaseY = entries[rowStart].bounds.minY;
      let rowHeight = Math.max(1, entries[rowStart].bounds.height);
      while (rowEnd < entries.length) {
        const tolerance = getPreviewRowTolerance(sheet.width, sheet.height, rowHeight, entries[rowEnd].bounds.height);
        if ((entries[rowEnd].bounds.minY - rowBaseY) > tolerance) {
          break;
        }
        rowHeight = Math.max(rowHeight, Math.max(1, entries[rowEnd].bounds.height));
        rowEnd += 1;
      }

      entries.slice(rowStart, rowEnd)
        .sort((left, right) => comparePosition(left, right, 'minX', 'minY'))
        .forEach((entry) => {
          const key = entry.morderNo || entry.part;
          if (!groups.has(key)) {
            groups.set(key, []);
          }
          groups.get(key).push(entry.part);
        });
      rowStart = rowEnd;
    }

    return Array.from(groups.values()).flat();
  };

  const syncProcessingOrder = (sheet, useInputOrder = false) => {
    const seen = new Set();
    const validInput = useInputOrder && sheet.parts.every((part, index, parts) => {
      const sequence = part.raw.processing_sequence ?? part.raw.processingSequence;
      if (Number(sequence) !== index + 1) return false;
      if (!part.morderNo || parts[index - 1]?.morderNo === part.morderNo) return true;
      if (seen.has(part.morderNo)) return false;
      seen.add(part.morderNo);
      return true;
    });
    if (!validInput) {
      sheet.parts = orderSheetParts(sheet);
    }
    sheet.parts.forEach((part, index) => {
      part.seq = index + 1;
      part.raw.processingSequence = part.seq;
      part.raw.processing_sequence = part.seq;
    });
    sheet.raw.parts = sheet.parts.map(part => part.raw);
    sheet.previewDirty = true;
  };

  const ensureSheetPreviewSvgs = (sheet, options = {}) => {
    if (!sheet) {
      return false;
    }
    const buildPreview = global.ResultEditor?.buildSheetPreviewSvg;
    if (typeof buildPreview !== 'function') {
      return false;
    }
    const force = Boolean(options.force || sheet.previewDirty);
    if (force || !sheet.frontPreviewSvg) {
      sheet.frontPreviewSvg = buildPreview(state, sheet, 'front') || '';
    }
    if (force || !sheet.backPreviewSvg) {
      sheet.backPreviewSvg = buildPreview(state, sheet, 'back') || '';
    }
    sheet.previewDirty = false;
    return true;
  };

  const buildPartDraft = (part, sheet, updates = {}) => {
    const draft = clone(part);
    applyPartPose(draft, updates, state.viewSide, sheet);
    return clampPartInsideSheet(draft, sheet, state.viewSide) ? draft : null;
  };

  const fitViewportToBoard = () => {
    state.viewport = buildViewportForBoard(state.board, state.viewport);
    return true;
  };

  const getNextSheetId = () => {
    return makeGeneratedSheetId();
  };

  const loadResult = (result) => {
    resetState();
    const normalizedInput = normalizeEditorInput(result);
    const source = normalizedInput.result;
    state.taskId = normalizedInput.taskId;
    state.taskStatus = normalizedInput.taskStatus;
    state.sourceRequestHash = normalizedInput.sourceRequestHash;
    state.partGap = Math.max(0, toNumber(source.partGap, 0));
    state.interactionMode = normalizeInteractionMode(source.interactionMode);
    state.viewSide = normalizeViewSide(source.viewSide);

    const contourItems = Array.isArray(source.contours) ? source.contours : [];
    contourItems.forEach((contour, index) => {
      const contourId = normalizeContourKey(contour.contourId ?? contour.contour_id ?? contour.id, `contour-${index + 1}`);
      state.contours.set(contourId, clone(contour));
    });

    const failureItems = Array.isArray(source.unplacedParts) ? source.unplacedParts : [];
    failureItems.forEach((part, index) => {
      const contourId = normalizeContourKey(part.contourId ?? part.contour_id);
      const morderNo = part.morder_no || part.morderNo;
      const key = morderNo && contourId ? `${morderNo}:${contourId}` : (part.id || `failure-${index + 1}`);
      state.failurePool.set(key, clone(part));
    });

    const manualItems = Array.isArray(source.manualEditPool) ? source.manualEditPool : [];
    manualItems.forEach((part, index) => {
      const key = part.id || `manual-${index + 1}`;
      state.manualEditPool.set(key, clone(part));
    });

    const sourceSheets = Array.isArray(source.sheets) && source.sheets.length > 0
      ? source.sheets
      : [{
        sheetId: source.activeSheetId || makeGeneratedSheetId(),
        width: source.board?.width || 0,
        height: source.board?.height || 0,
        marginTop: source.board?.marginTop || 0,
        marginBottom: source.board?.marginBottom || 0,
        marginLeft: source.board?.marginLeft || 0,
        marginRight: source.board?.marginRight || 0,
        parts: Array.isArray(source.parts) ? source.parts : [],
      }];

    const sheets = sourceSheets
      .map((sheet, index) => normalizeSheet(sheet, index, state.partGap, state.contours))
      .sort((left, right) => {
        const leftNo = String(left.sheetNo || left.sheetId || '');
        const rightNo = String(right.sheetNo || right.sheetId || '');
        if (leftNo && rightNo && leftNo !== rightNo) {
          return leftNo.localeCompare(rightNo);
        }
        if (left.seqNo !== right.seqNo) {
          return left.seqNo - right.seqNo;
        }
        return leftNo.localeCompare(rightNo);
      });

    sheets.forEach((sheet) => {
      state.sheets.set(sheet.sheetId, sheet);
    });
    sheets.forEach((sheet) => {
      syncProcessingOrder(sheet, true);
      ensureSheetPreviewSvgs(sheet);
    });

    state.sheetTemplates = buildSheetTemplates(normalizedInput.sheetTemplates, sheets, state.partGap);

    state.unplacedParts = failureItems.map((part, index) => normalizeUnplacedPart(part, index, state.contours));
    state.selectedAddPartId = state.unplacedParts[0] ? state.unplacedParts[0].id : null;

    state.activeSheetId = source.activeSheetId && state.sheets.has(source.activeSheetId)
      ? source.activeSheetId
      : (sheets[0] ? sheets[0].sheetId : null);

    state.viewport = source.viewport ? { ...createViewport(), ...clone(source.viewport) } : createViewport();
    state.history.length = 0;
    state.redoStack.length = 0;
    state.dragState = null;
    syncActiveSheetViews({ fitViewport: true });
    state.appliedSnapshot = snapshot();
  };

  const checkpointHistory = () => {
    pushHistory();
    return true;
  };

  const movePart = (partId, dx, dy, options = {}) => {
    const location = findPartLocation(partId);
    if (!location) {
      return false;
    }
    const nextPart = buildPartDraft(location.part, location.sheet, {
      x: location.part.x + toNumber(dx, 0),
      y: location.part.y + toNumber(dy, 0),
      moveOffsetX: options.moveOffsetX !== undefined ? options.moveOffsetX : dx,
      moveOffsetY: options.moveOffsetY !== undefined ? options.moveOffsetY : dy,
    });
    if (!nextPart) {
      return false;
    }
    return applyMutation(() => {
      const sheet = state.sheets.get(location.sheetId);
      sheet.parts[location.index] = nextPart;
      syncProcessingOrder(sheet);
    }, options);
  };

  const setPartRotation = (partId, nextRotation, options = {}) => {
    const location = findPartLocation(partId);
    if (!location) {
      return false;
    }
    const nextPart = buildPartDraft(location.part, location.sheet, { rotation: nextRotation });
    if (!nextPart) {
      return false;
    }
    return applyMutation(() => {
      const sheet = state.sheets.get(location.sheetId);
      sheet.parts[location.index] = nextPart;
      syncProcessingOrder(sheet);
    }, options);
  };

  const rotatePart = (partId, nextRotationOrOptions, maybeOptions) => {
    if (typeof nextRotationOrOptions === 'number') {
      return setPartRotation(partId, nextRotationOrOptions, maybeOptions || {});
    }
    const options = nextRotationOrOptions || {};
    const location = findPartLocation(partId);
    if (!location) {
      return false;
    }
    return setPartRotation(partId, location.part.rotation + 90, options);
  };

  const deletePart = (partId, options = {}) => {
    const location = findPartLocation(partId);
    if (!location) {
      return false;
    }
    return applyMutation(() => {
      const sheet = state.sheets.get(location.sheetId);
      const [removed] = sheet.parts.splice(location.index, 1);
      syncProcessingOrder(sheet);
      const requeued = normalizeUnplacedPart(removed.raw || removed, state.unplacedParts.length, state.contours);
      requeued.quantity = 1;
      const key = getUnplacedPartKey(requeued);
      const existing = key
        ? state.unplacedParts.find((item) => getUnplacedPartKey(item) === key)
        : null;
      const poolItem = existing || requeued;
      const sortNumber = removed.raw.sortNumber ?? removed.raw.sortnumber;
      if (sortNumber != null) {
        poolItem.returnedSortNumbers.push(sortNumber);
      }
      if (existing) {
        existing.quantity = normalizeUnplacedQuantity(existing.quantity) + 1;
      } else {
        state.unplacedParts.push(requeued);
      }
      state.manualEditPool.set(removed.id, clone(removed.raw || removed));
      setSelection(null, null);
      syncSelectedAddPart();
    }, options);
  };

  const selectPart = (partId) => {
    const location = findPartLocation(partId);
    if (!location) {
      setSelection(null, null);
      return false;
    }
    if (state.activeSheetId !== location.sheetId) {
      state.activeSheetId = location.sheetId;
      syncActiveSheetViews({ fitViewport: false });
    }
    setSelection('part', partId);
    return true;
  };

  const setActiveSheet = (sheetId, options = {}) => {
    if (!state.sheets.has(sheetId)) {
      return false;
    }
    const changed = state.activeSheetId !== sheetId;
    if (options.recordHistory) {
      pushHistory();
    }
    state.activeSheetId = sheetId;
    if (changed && options.enterPreviewOnChange !== false) {
      state.interactionMode = 'preview';
    }
    syncActiveSheetViews({ fitViewport: options.resetViewport !== false });
    return true;
  };

  const updateViewport = (nextViewport) => {
    state.viewport = { ...state.viewport, ...clone(nextViewport) };
    return true;
  };

  const setInteractionMode = (mode) => {
    const nextMode = normalizeInteractionMode(mode);
    if (state.interactionMode === nextMode) {
      return false;
    }
    state.interactionMode = nextMode;
    return true;
  };

  const setViewSide = (side) => {
    const normalizedSide = normalizeViewSide(side);
    if (state.viewSide === normalizedSide) {
      return false;
    }
    state.viewSide = normalizedSide;
    syncActiveSheetViews({ fitViewport: false });
    return true;
  };

  const setSelectedAddPart = (partId) => {
    if (!state.unplacedParts.some((item) => item.id === partId)) {
      return false;
    }
    state.selectedAddPartId = partId;
    return true;
  };

  const addDraftSheet = (sheetType) => {
    const template = state.sheetTemplates.find((item) => item.type === sheetType) || state.sheetTemplates[0];
    if (!template) {
      return false;
    }
    return applyMutation(() => {
      const sheetId = getNextSheetId();
      const nextSheet = {
        sheetId,
        sheetNo: sheetId,
        seqNo: state.sheets.size + 1,
        sizeType: template.type,
        material: template.material || null,
        width: Math.max(0, toNumber(template.width, 0)),
        height: Math.max(0, toNumber(template.height, 0)),
        thickness: Math.max(0, toNumber(template.thickness, 0)),
        marginTop: normalizeMargin(template.marginTop),
        marginBottom: normalizeMargin(template.marginBottom),
        marginLeft: normalizeMargin(template.marginLeft),
        marginRight: normalizeMargin(template.marginRight),
        partGap: Math.max(0, toNumber(template.partGap, state.partGap)),
        utilization: 0,
        packageUtilizationRate: 0,
        status: '草稿',
        parts: [],
        raw: {
          sheetId,
          sizeType: template.type,
          material: template.material || null,
          width: Math.max(0, toNumber(template.width, 0)),
          height: Math.max(0, toNumber(template.height, 0)),
          thickness: Math.max(0, toNumber(template.thickness, 0)),
          marginTop: normalizeMargin(template.marginTop),
          marginBottom: normalizeMargin(template.marginBottom),
          marginLeft: normalizeMargin(template.marginLeft),
          marginRight: normalizeMargin(template.marginRight),
        },
      };
      state.sheets.set(sheetId, nextSheet);
      state.activeSheetId = sheetId;
      setSelection(null, null);
      syncActiveSheetViews({ fitViewport: true });
    });
  };

  const getDefaultInsertPoint = (sheet, part) => {
    const currentCount = Array.isArray(sheet?.parts) ? sheet.parts.length : 0;
    const slot = currentCount % 5;
    const usableArea = getSheetUsableArea(sheet);
    const width = Math.max(0, toNumber(part.width, 0));
    const height = Math.max(0, toNumber(part.height, 0));
    const x = usableArea.x + Math.max(0, (usableArea.width - width) / 2 + (slot - 2) * Math.max(40, width * 0.28));
    const y = usableArea.y + Math.max(0, (usableArea.height - height) / 2 + (slot % 2 === 0 ? 1 : -1) * Math.max(28, height * 0.24));
    return {
      x: Math.min(Math.max(usableArea.x, x), Math.max(usableArea.x, usableArea.maxX - width)),
      y: Math.min(Math.max(usableArea.y, y), Math.max(usableArea.y, usableArea.maxY - height)),
    };
  };

  const formatScalarMm = (value) => {
    const numeric = toNumber(value, 0);
    if (Math.abs(numeric - Math.round(numeric)) < 0.001) {
      return String(Math.round(numeric));
    }
    return numeric.toFixed(1);
  };

  const addPartToActiveSheet = (partId) => {
    const activeSheet = getActiveSheet();
    if (!activeSheet) {
      setActionFeedback({
        ok: false,
        reason: 'no_sheet',
        message: '当前没有活动板材，无法添加工件',
      });
      return false;
    }
    const index = state.unplacedParts.findIndex((item) => item.id === (partId || state.selectedAddPartId));
    if (index === -1) {
      setActionFeedback({
        ok: false,
        reason: 'no_part',
        message: '没有可添加的未排工件',
      });
      return false;
    }
    const sourcePart = state.unplacedParts[index];
    const remaining = normalizeUnplacedQuantity(sourcePart.quantity);
    if (remaining <= 0) {
      setActionFeedback({
        ok: false,
        reason: 'no_part',
        message: '该工件剩余数量为 0',
      });
      return false;
    }
    const instanceId = `${sourcePart.id || 'part'}-n${activeSheet.parts.length + 1}-${Date.now()}`;
    const point = getDefaultInsertPoint(activeSheet, sourcePart);
    const sortNumber = sourcePart.returnedSortNumbers?.[0] ??
      sourcePart.raw?.sortNumber ?? sourcePart.raw?.sortnumber ?? sourcePart.seq;
    const nextPart = normalizePart({
      ...(sourcePart.raw || {}),
      id: instanceId,
      morder_no: sourcePart.morderNo,
      sortNumber,
      sortnumber: sortNumber,
      contour_id: sourcePart.contourId,
      marginX: sourcePart.marginX,
      marginY: sourcePart.marginY,
      boundingBox: { width: sourcePart.baseWidth, height: sourcePart.baseHeight },
      front: {
        ...(sourcePart.raw?.front || {}),
        x: point.x,
        y: point.y,
        rotation: 0,
      },
      back: sourcePart.raw?.back,
      moveOffsetX: 0,
      moveOffsetY: 0,
    }, activeSheet.parts.length, state.contours);
    ensurePartSidePoses(nextPart, activeSheet);
    syncPartPoseForSide(nextPart, activeSheet, state.viewSide);

    const needW = Math.max(0, toNumber(nextPart.width, 0));
    const needH = Math.max(0, toNumber(nextPart.height, 0));
    if (needW <= 0 || needH <= 0) {
      setActionFeedback({
        ok: false,
        reason: 'invalid_size',
        message: '工件轮廓尺寸缺失或无效，无法放置',
        details: { needW, needH },
      });
      return false;
    }

    const usableArea = getSheetUsableArea(activeSheet);
    if (!clampPartInsideSheet(nextPart, activeSheet, state.viewSide)) {
      setActionFeedback({
        ok: false,
        reason: 'too_large',
        message: `工件尺寸 ${formatScalarMm(needW)}×${formatScalarMm(needH)} mm 超过可用区 ${formatScalarMm(usableArea.width)}×${formatScalarMm(usableArea.height)} mm，无法添加`,
        details: {
          needW,
          needH,
          availW: usableArea.width,
          availH: usableArea.height,
        },
      });
      return false;
    }
    return applyMutation(() => {
      sourcePart.returnedSortNumbers?.shift();
      const nextQuantity = remaining - 1;
      if (nextQuantity <= 0) {
        state.unplacedParts.splice(index, 1);
      } else {
        state.unplacedParts[index].quantity = nextQuantity;
      }
      activeSheet.parts.push(nextPart);
      syncProcessingOrder(activeSheet);
      syncSelectedAddPart();
      setSelection('part', nextPart.id);
      setActionFeedback({
        ok: true,
        reason: 'added',
        message: nextQuantity > 0 ? `已添加，剩余 ${nextQuantity}` : '已添加',
      });
    });
  };

  const commitChanges = () => {
    const activeSheet = getActiveSheet();
    if (activeSheet) {
      activeSheet.status = activeSheet.parts.length > 0 ? '已经完成' : '草稿';
    }
    for (const sheet of state.sheets.values()) {
      if (sheet.previewDirty || sheet === activeSheet) {
        ensureSheetPreviewSvgs(sheet, { force: true });
      }
    }
    state.appliedSnapshot = snapshot();
    return true;
  };

  const discardChanges = () => {
    if (!state.appliedSnapshot) {
      return false;
    }
    const nextMode = state.interactionMode;
    restore(state.appliedSnapshot);
    state.interactionMode = nextMode;
    return true;
  };

  const undo = () => {
    const entry = state.history.pop();
    if (!entry) {
      return false;
    }
    state.redoStack.push(snapshot());
    restore(entry);
    return true;
  };

  const redo = () => {
    const entry = state.redoStack.pop();
    if (!entry) {
      return false;
    }
    state.history.push(snapshot());
    restore(entry);
    return true;
  };

  global.ResultEditor = {
    state,
    loadResult,
    movePart,
    rotatePart,
    setPartRotation,
    deletePart,
    selectPart,
    setActiveSheet,
    setInteractionMode,
    setViewSide,
    updateViewport,
    fitViewportToBoard,
    setSelectedAddPart,
    addDraftSheet,
    addPartToActiveSheet,
    getUnplacedInstanceTotal,
    getUnplacedPartKey,
    getSheetUsableArea,
    ensureSheetPreviewSvgs,
    checkpointHistory,
    commitChanges,
    discardChanges,
    undo,
    redo,
    getRawPose,
  };
})(globalThis);
