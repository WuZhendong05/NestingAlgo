(function (global) {
  const toCanvasX = (viewport, value) => viewport.offsetX + value * viewport.zoom;
  const toCanvasY = (viewport, boardHeight, value) => viewport.offsetY + (boardHeight - value) * viewport.zoom;
  const toCanvasPoint = (viewport, boardHeight, point) => ({
    x: toCanvasX(viewport, point.x),
    y: toCanvasY(viewport, boardHeight, point.y),
  });

  const toNumber = (value, fallback = 0) => {
    const numeric = Number(value);
    return Number.isFinite(numeric) ? numeric : fallback;
  };

  const POINT_TOLERANCE = 1e-6;

  const decodeArcAngleDegrees = (value, angleScale = 1) => {
    const angle = toNumber(value, 0);
    if (angleScale > 1 && Math.abs(angle) > 360 + POINT_TOLERANCE) {
      return angle / angleScale;
    }
    return angle;
  };

  const decodeEllipseParamRadians = (value, angleScale = 1) => {
    const param = toNumber(value, 0);
    if (angleScale > 1 && Math.abs(param) > Math.PI * 2 + POINT_TOLERANCE) {
      return param / angleScale;
    }
    return param;
  };

  const normalizeContourKey = (value) => {
    if (value === undefined || value === null) {
      return null;
    }
    const normalized = String(value).trim();
    return normalized || null;
  };

  const normalizePoint = (point, scale = 1) => {
    if (Array.isArray(point)) {
      return {
        x: toNumber(point[0], 0) / scale,
        y: toNumber(point[1], 0) / scale,
      };
    }
    return {
      x: toNumber(point?.x, 0) / scale,
      y: toNumber(point?.y, 0) / scale,
    };
  };

  const normalizePoints = (points, scale = 1) => Array.isArray(points)
    ? points.map((point) => normalizePoint(point, scale))
    : [];

  const pointsFromFlatList = (values, scale = 1) => {
    if (!Array.isArray(values)) {
      return [];
    }
    const points = [];
    for (let index = 0; index + 1 < values.length; index += 2) {
      points.push({
        x: toNumber(values[index], 0) / scale,
        y: toNumber(values[index + 1], 0) / scale,
      });
    }
    return points;
  };

  const pointsFromAnyList = (values, scale = 1) => {
    if (!Array.isArray(values)) {
      return [];
    }
    if (values.length > 0 && typeof values[0] === 'number') {
      return pointsFromFlatList(values, scale);
    }
    return normalizePoints(values, scale);
  };

  const pointsEqual = (left, right) => Boolean(
    left
    && right
    && Math.abs(left.x - right.x) <= POINT_TOLERANCE
    && Math.abs(left.y - right.y) <= POINT_TOLERANCE,
  );

  const appendDistinctPoint = (target, point) => {
    if (!point) {
      return;
    }
    const nextPoint = normalizePoint(point);
    const lastPoint = target[target.length - 1];
    if (!pointsEqual(lastPoint, nextPoint)) {
      target.push(nextPoint);
    }
  };

  const closeRing = (points) => {
    if (points.length > 1) {
      appendDistinctPoint(points, points[0]);
    }
    return points;
  };

  const sampleCircularArc = (center, radius, startAngle, endAngle, ccw, stepRadians = Math.PI / 24) => {
    let delta = endAngle - startAngle;
    if (ccw) {
      while (delta <= 0) {
        delta += Math.PI * 2;
      }
    } else {
      while (delta >= 0) {
        delta -= Math.PI * 2;
      }
    }
    const segments = Math.max(1, Math.ceil(Math.abs(delta) / stepRadians));
    const points = [];
    for (let index = 0; index <= segments; index += 1) {
      const angle = startAngle + (delta * index / segments);
      points.push({
        x: center.x + radius * Math.cos(angle),
        y: center.y + radius * Math.sin(angle),
      });
    }
    return points;
  };

  const normalizeRadians = (angle) => {
    let normalized = angle % (Math.PI * 2);
    if (normalized < 0) {
      normalized += Math.PI * 2;
    }
    return normalized;
  };

  const resolveParametricSweep = (startParam, endParam, ccw) => {
    let delta = endParam - startParam;
    if (Math.abs(delta) <= 1e-9) {
      return ccw ? Math.PI * 2 : -Math.PI * 2;
    }
    if (ccw) {
      while (delta <= 0) {
        delta += Math.PI * 2;
      }
    } else {
      while (delta >= 0) {
        delta -= Math.PI * 2;
      }
    }
    return delta;
  };

  const pointOnEllipse = (center, majorAxis, minorToMajorRatio, parameter) => {
    const minorAxis = {
      x: -majorAxis.y * minorToMajorRatio,
      y: majorAxis.x * minorToMajorRatio,
    };
    return {
      x: center.x + majorAxis.x * Math.cos(parameter) + minorAxis.x * Math.sin(parameter),
      y: center.y + majorAxis.y * Math.cos(parameter) + minorAxis.y * Math.sin(parameter),
    };
  };

  const sampleEllipse = (center, majorAxis, minorToMajorRatio, startParam, endParam, ccw) => {
    const majorRadius = Math.hypot(majorAxis.x, majorAxis.y);
    const minorRadius = majorRadius * Math.abs(minorToMajorRatio);
    if (majorRadius <= 0 || minorRadius <= 0) {
      return [];
    }
    const normalizedStart = normalizeRadians(startParam);
    const normalizedEnd = normalizeRadians(endParam);
    const sweep = resolveParametricSweep(normalizedStart, normalizedEnd, ccw);
    const arcLength = Math.abs(sweep) * (majorRadius + minorRadius) * 0.5;
    const segments = Math.max(8, Math.ceil(arcLength / 0.5));
    const points = [];
    for (let index = 0; index <= segments; index += 1) {
      const t = index / segments;
      points.push(pointOnEllipse(center, majorAxis, minorToMajorRatio, normalizedStart + sweep * t));
    }
    return points;
  };

  const sampleBulgeSegment = (start, end, bulge) => {
    const chord = Math.hypot(end.x - start.x, end.y - start.y);
    if (!chord || Math.abs(bulge) < 1e-9) {
      return [start, end];
    }
    const absBulge = Math.abs(bulge);
    const centerOffset = chord * (1 - absBulge * absBulge) / (4 * bulge);
    const radius = chord * (1 + absBulge * absBulge) / (4 * absBulge);
    const midpoint = {
      x: (start.x + end.x) / 2,
      y: (start.y + end.y) / 2,
    };
    const normal = {
      x: -(end.y - start.y) / chord,
      y: (end.x - start.x) / chord,
    };
    const center = {
      x: midpoint.x + normal.x * centerOffset,
      y: midpoint.y + normal.y * centerOffset,
    };
    const startAngle = Math.atan2(start.y - center.y, start.x - center.x);
    const endAngle = startAngle + (4 * Math.atan(bulge));
    return sampleCircularArc(center, radius, startAngle, endAngle, bulge >= 0);
  };

  const catmullRomPoint = (p0, p1, p2, p3, t) => {
    const t2 = t * t;
    const t3 = t2 * t;
    return {
      x: 0.5 * ((2 * p1.x) + (-p0.x + p2.x) * t + (2 * p0.x - 5 * p1.x + 4 * p2.x - p3.x) * t2 + (-p0.x + 3 * p1.x - 3 * p2.x + p3.x) * t3),
      y: 0.5 * ((2 * p1.y) + (-p0.y + p2.y) * t + (2 * p0.y - 5 * p1.y + 4 * p2.y - p3.y) * t2 + (-p0.y + 3 * p1.y - 3 * p2.y + p3.y) * t3),
    };
  };

  const sampleSplinePointsFallback = (primitive, lengthScale) => {
    const degree = Math.max(1, Math.round(toNumber(primitive?.[1], 3)));
    const closed = Boolean(toNumber(primitive?.[2], 0));
    const controlPoints = pointsFromAnyList(primitive?.[3], lengthScale);
    if (controlPoints.length <= 2) {
      return controlPoints.slice();
    }

    const getPoint = (index) => {
      if (closed) {
        const normalized = ((index % controlPoints.length) + controlPoints.length) % controlPoints.length;
        return controlPoints[normalized];
      }
      if (index < 0) {
        return controlPoints[0];
      }
      if (index >= controlPoints.length) {
        return controlPoints[controlPoints.length - 1];
      }
      return controlPoints[index];
    };

    const samplesPerSegment = Math.max(8, degree * 4);
    const segmentCount = closed ? controlPoints.length : controlPoints.length - 1;
    const points = [];

    for (let segmentIndex = 0; segmentIndex < segmentCount; segmentIndex += 1) {
      for (let stepIndex = 0; stepIndex < samplesPerSegment; stepIndex += 1) {
        if (segmentIndex > 0 && stepIndex === 0) {
          continue;
        }
        const point = catmullRomPoint(
          getPoint(segmentIndex - 1),
          getPoint(segmentIndex),
          getPoint(segmentIndex + 1),
          getPoint(segmentIndex + 2),
          stepIndex / samplesPerSegment,
        );
        appendDistinctPoint(points, point);
      }
    }

    appendDistinctPoint(points, controlPoints[controlPoints.length - 1]);
    if (closed) {
      closeRing(points);
    }
    return points;
  };

  const findSplineSpan = (controlCount, degree, parameter, knots) => {
    const lastControlIndex = controlCount - 1;
    if (parameter >= knots[lastControlIndex + 1] - POINT_TOLERANCE) {
      return lastControlIndex;
    }
    if (parameter <= knots[degree] + POINT_TOLERANCE) {
      return degree;
    }

    let low = degree;
    let high = lastControlIndex + 1;
    let mid = Math.floor((low + high) / 2);
    while (parameter < knots[mid] || parameter >= knots[mid + 1]) {
      if (parameter < knots[mid]) {
        high = mid;
      } else {
        low = mid;
      }
      mid = Math.floor((low + high) / 2);
    }
    return mid;
  };

  const buildSplineBasis = (span, parameter, degree, knots) => {
    const basis = new Array(degree + 1).fill(0);
    const left = new Array(degree + 1).fill(0);
    const right = new Array(degree + 1).fill(0);
    basis[0] = 1;

    for (let basisIndex = 1; basisIndex <= degree; basisIndex += 1) {
      left[basisIndex] = parameter - knots[span + 1 - basisIndex];
      right[basisIndex] = knots[span + basisIndex] - parameter;
      let saved = 0;
      for (let basisOffset = 0; basisOffset < basisIndex; basisOffset += 1) {
        const denominator = right[basisOffset + 1] + left[basisIndex - basisOffset];
        const contribution = Math.abs(denominator) <= POINT_TOLERANCE ? 0 : basis[basisOffset] / denominator;
        basis[basisOffset] = saved + right[basisOffset + 1] * contribution;
        saved = left[basisIndex - basisOffset] * contribution;
      }
      basis[basisIndex] = saved;
    }

    return basis;
  };

  const evaluateSplinePoint = (controlPoints, weights, knots, degree, parameter) => {
    const span = findSplineSpan(controlPoints.length, degree, parameter, knots);
    const basis = buildSplineBasis(span, parameter, degree, knots);
    let weightedX = 0;
    let weightedY = 0;
    let weightSum = 0;

    for (let basisIndex = 0; basisIndex <= degree; basisIndex += 1) {
      const controlIndex = span - degree + basisIndex;
      const point = controlPoints[controlIndex];
      const weight = weights[controlIndex];
      const influence = basis[basisIndex] * weight;
      weightedX += point.x * influence;
      weightedY += point.y * influence;
      weightSum += influence;
    }

    if (Math.abs(weightSum) <= POINT_TOLERANCE) {
      return controlPoints[Math.max(0, Math.min(controlPoints.length - 1, span - degree))];
    }

    return {
      x: weightedX / weightSum,
      y: weightedY / weightSum,
    };
  };

  const sampleSplinePoints = (primitive, lengthScale) => {
    const controlPoints = pointsFromAnyList(primitive?.[3], lengthScale);
    if (controlPoints.length <= 2) {
      return controlPoints.slice();
    }

    const requestedDegree = Math.max(1, Math.round(toNumber(primitive?.[1], 3)));
    const degree = Math.min(requestedDegree, controlPoints.length - 1);
    const closed = Boolean(toNumber(primitive?.[2], 0));
    const knots = Array.isArray(primitive?.[4])
      ? primitive[4]
        .map((value) => toNumber(value, Number.NaN))
        .filter((value) => Number.isFinite(value))
      : [];
    const hasValidKnots = knots.length === controlPoints.length + degree + 1
      && knots.every((value, index) => index === 0 || value + POINT_TOLERANCE >= knots[index - 1]);
    if (!hasValidKnots) {
      return sampleSplinePointsFallback(primitive, lengthScale);
    }

    const rawWeights = Array.isArray(primitive?.[5]) ? primitive[5] : [];
    const weights = controlPoints.map((_, index) => {
      const value = index < rawWeights.length ? toNumber(rawWeights[index], 1) : 1;
      return Number.isFinite(value) && Math.abs(value) > POINT_TOLERANCE ? value : 1;
    });
    const startParameter = knots[degree];
    const endParameter = knots[controlPoints.length];
    if (!(endParameter > startParameter + POINT_TOLERANCE)) {
      return sampleSplinePointsFallback(primitive, lengthScale);
    }

    let controlPolygonLength = 0;
    for (let index = 1; index < controlPoints.length; index += 1) {
      controlPolygonLength += Math.hypot(
        controlPoints[index].x - controlPoints[index - 1].x,
        controlPoints[index].y - controlPoints[index - 1].y,
      );
    }

    const domainLength = endParameter - startParameter;
    const targetSamples = Math.max(
      16,
      Math.ceil(controlPolygonLength / 0.5),
      (controlPoints.length - degree) * 6,
    );
    const points = [];

    for (let span = degree; span < controlPoints.length; span += 1) {
      const spanStart = knots[span];
      const spanEnd = knots[span + 1];
      if (!(spanEnd > spanStart + POINT_TOLERANCE)) {
        continue;
      }
      const spanSamples = Math.max(4, Math.ceil(((spanEnd - spanStart) / domainLength) * targetSamples));
      for (let sampleIndex = 0; sampleIndex < spanSamples; sampleIndex += 1) {
        const parameter = spanStart + ((spanEnd - spanStart) * sampleIndex / spanSamples);
        appendDistinctPoint(points, evaluateSplinePoint(controlPoints, weights, knots, degree, parameter));
      }
    }

    appendDistinctPoint(points, evaluateSplinePoint(controlPoints, weights, knots, degree, endParameter));
    if (!points.length) {
      return sampleSplinePointsFallback(primitive, lengthScale);
    }
    if (closed) {
      closeRing(points);
    }
    return points;
  };

  const primitiveToPoints = (primitive, lengthScale, angleScale) => {
    if (!Array.isArray(primitive) || primitive.length === 0) {
      return [];
    }
    const type = String(primitive[0] || '').toUpperCase();
    switch (type) {
      case 'L':
        return [
          normalizePoint([primitive[1], primitive[2]], lengthScale),
          normalizePoint([primitive[3], primitive[4]], lengthScale),
        ];
      case 'P': {
        const closed = Boolean(toNumber(primitive[1], 0));
        const points = pointsFromAnyList(primitive[2], lengthScale);
        if (closed) {
          closeRing(points);
        }
        return points;
      }
      case 'LW': {
        const closed = Boolean(toNumber(primitive[1], 0));
        const raw = Array.isArray(primitive[2]) ? primitive[2] : [];
        const vertices = [];
        for (let index = 0; index + 2 < raw.length; index += 3) {
          vertices.push({
            x: toNumber(raw[index], 0) / lengthScale,
            y: toNumber(raw[index + 1], 0) / lengthScale,
            bulge: toNumber(raw[index + 2], 0),
          });
        }
        if (vertices.length <= 1) {
          return vertices.map(({ x, y }) => ({ x, y }));
        }
        const points = [];
        const segmentCount = closed ? vertices.length : vertices.length - 1;
        for (let index = 0; index < segmentCount; index += 1) {
          const current = vertices[index];
          const next = vertices[(index + 1) % vertices.length];
          const segmentPoints = Math.abs(current.bulge) > 1e-9
            ? sampleBulgeSegment(current, next, current.bulge)
            : [current, next];
          segmentPoints.forEach((point) => appendDistinctPoint(points, point));
        }
        if (closed) {
          closeRing(points);
        }
        return points;
      }
      case 'A': {
        const center = normalizePoint([primitive[1], primitive[2]], lengthScale);
        const radius = Math.abs(toNumber(primitive[3], 0) / lengthScale);
        const startAngle = decodeArcAngleDegrees(primitive[4], angleScale);
        const endAngle = decodeArcAngleDegrees(primitive[5], angleScale);
        const ccw = Boolean(primitive[6] ?? true);
        return sampleCircularArc(center, radius, startAngle * Math.PI / 180, endAngle * Math.PI / 180, ccw);
      }
      case 'C': {
        const center = normalizePoint([primitive[1], primitive[2]], lengthScale);
        const radius = Math.abs(toNumber(primitive[3], 0) / lengthScale);
        return sampleCircularArc(center, radius, 0, Math.PI * 2, true);
      }
      case 'E': {
        const center = normalizePoint([primitive[1], primitive[2]], lengthScale);
        const majorAxis = normalizePoint([primitive[3], primitive[4]], lengthScale);
        const minorToMajorRatio = toNumber(primitive[5], 0);
        const startParam = decodeEllipseParamRadians(primitive[6], angleScale);
        const endParam = decodeEllipseParamRadians(primitive[7], angleScale);
        const ccw = primitive.length <= 8 ? true : Boolean(primitive[8]);
        const points = sampleEllipse(center, majorAxis, minorToMajorRatio, startParam, endParam, ccw);
        const sweep = Math.abs(endParam - startParam);
        if (points.length > 2 && (Math.abs(sweep % (Math.PI * 2)) <= 1e-6 || Math.abs(sweep - Math.PI * 2) <= 1e-6)) {
          closeRing(points);
        }
        return points;
      }
      case 'S':
        return sampleSplinePoints(primitive, lengthScale);
      default:
        return [];
    }
  };

  const isClosedPrimitive = (primitive, angleScale) => {
    if (!Array.isArray(primitive) || primitive.length === 0) {
      return false;
    }
    const type = String(primitive[0] || '').toUpperCase();
    if (type === 'P' || type === 'LW') {
      return Boolean(toNumber(primitive[1], 0));
    }
    if (type === 'S') {
      return Boolean(toNumber(primitive[2], 0));
    }
    if (type === 'C') {
      return true;
    }
    if (type === 'E') {
      const startParam = decodeEllipseParamRadians(primitive[6], angleScale);
      const endParam = decodeEllipseParamRadians(primitive[7], angleScale);
      const sweep = Math.abs(endParam - startParam);
      return Math.abs(sweep % (Math.PI * 2)) <= 1e-6 || Math.abs(sweep - Math.PI * 2) <= 1e-6;
    }
    return false;
  };

  const buildSemanticGeometry = (semanticGeometry, lengthScale, angleScale) => {
    const rings = semanticGeometry.r
      .map((ring) => {
        const isHole = Array.isArray(ring) ? Boolean(toNumber(ring[0], 0)) : Boolean(ring?.isHole);
        const primitives = Array.isArray(ring)
          ? (Array.isArray(ring[1]) ? ring[1] : [])
          : (Array.isArray(ring?.primitives) ? ring.primitives : []);
        const explicitClosed = Array.isArray(ring) ? null : (typeof ring?.closed === 'boolean' ? ring.closed : null);
        const ringPoints = [];
        primitives.forEach((primitive) => {
          const primitivePoints = primitiveToPoints(primitive, lengthScale, angleScale);
          primitivePoints.forEach((point) => appendDistinctPoint(ringPoints, point));
        });
        const inferredClosed = primitives.some((primitive) => isClosedPrimitive(primitive, angleScale))
          || (ringPoints.length > 1 && pointsEqual(ringPoints[0], ringPoints[ringPoints.length - 1]));
        const closed = explicitClosed === null ? inferredClosed : explicitClosed;
        if (closed && ringPoints.length > 2) {
          closeRing(ringPoints);
        }
        return { isHole, points: ringPoints, closed };
      })
      .filter((ring) => ring.points.length > 0);

    const outerRings = rings.filter((ring) => !ring.isHole && ring.closed).map((ring) => ring.points);
    if (!outerRings.length) {
      const allPoints = rings.flatMap((ring) => ring.points);
      if (!allPoints.length) {
        return null;
      }
      return {
        outer: rings[0].points,
        outers: [],
        holes: [],
        paths: rings.map((ring) => ({ points: ring.points, closed: ring.closed, isHole: ring.isHole })),
        bounds: getBoundingBox(allPoints),
        renderMode: 'stroke',
      };
    }

    const holeRings = rings.filter((ring) => ring.isHole && ring.closed).map((ring) => ring.points);
    const pathRings = rings.map((ring) => ({ points: ring.points, closed: ring.closed, isHole: ring.isHole }));
    const allPoints = [...outerRings, ...holeRings].flat();

    return {
      outer: outerRings[0],
      outers: outerRings,
      holes: holeRings,
      paths: pathRings,
      bounds: getBoundingBox(allPoints),
      renderMode: pathRings.some((ring) => !ring.closed) ? 'stroke' : 'fill',
    };
  };

  const scoreGeometryAgainstBoundingBox = (geometry, boundingBox) => {
    if (!geometry || !boundingBox) {
      return Number.POSITIVE_INFINITY;
    }
    const targetWidth = toNumber(boundingBox.width, 0);
    const targetHeight = toNumber(boundingBox.height, 0);
    if (targetWidth <= 0 || targetHeight <= 0) {
      return Number.POSITIVE_INFINITY;
    }
    const width = Math.max(geometry.bounds.width, 1e-9);
    const height = Math.max(geometry.bounds.height, 1e-9);
    return Math.abs(width - targetWidth) / targetWidth + Math.abs(height - targetHeight) / targetHeight;
  };

  const decodeSemanticGeometryCandidate = (semanticGeometry, contour) => {
    if (!semanticGeometry || !Array.isArray(semanticGeometry.r)) {
      return null;
    }

    const quantizedLengthScale = Math.pow(10, Math.max(0, toNumber(semanticGeometry.q, 3)));
    const angleScale = Math.pow(10, Math.max(0, toNumber(semanticGeometry.qa, 3)));
    const candidates = [quantizedLengthScale];
    if (quantizedLengthScale !== 1) {
      candidates.push(1);
    }

    let bestGeometry = null;
    let bestScore = Number.POSITIVE_INFINITY;
    for (const lengthScale of candidates) {
      const geometry = buildSemanticGeometry(semanticGeometry, lengthScale, angleScale);
      if (!geometry) {
        continue;
      }
      if (!contour?.boundingBox) {
        return geometry;
      }
      const score = scoreGeometryAgainstBoundingBox(geometry, contour.boundingBox);
      if (score < bestScore) {
        bestScore = score;
        bestGeometry = geometry;
      }
    }

    return bestGeometry;
  };

  const mergeTopologyWithRawHelperPaths = (topologyGeometry, rawGeometry) => {
    if (!topologyGeometry) {
      return rawGeometry;
    }
    if (!rawGeometry || !Array.isArray(rawGeometry.paths) || !rawGeometry.paths.length) {
      return topologyGeometry;
    }

    const distancePointToSegment = (point, start, end) => {
      const dx = end.x - start.x;
      const dy = end.y - start.y;
      const segmentLengthSq = dx * dx + dy * dy;
      if (segmentLengthSq <= POINT_TOLERANCE * POINT_TOLERANCE) {
        return Math.hypot(point.x - start.x, point.y - start.y);
      }
      const projection = Math.max(0, Math.min(1, (((point.x - start.x) * dx) + ((point.y - start.y) * dy)) / segmentLengthSq));
      const nearestX = start.x + dx * projection;
      const nearestY = start.y + dy * projection;
      return Math.hypot(point.x - nearestX, point.y - nearestY);
    };

    const topologySegments = (Array.isArray(topologyGeometry.paths) ? topologyGeometry.paths : [])
      .filter((path) => path.closed && Array.isArray(path.points) && path.points.length >= 2)
      .flatMap((path) => path.points.slice(1).map((point, index) => ({
        start: path.points[index],
        end: point,
      })));

    const pathCoveredByTopologyBoundary = (path) => {
      if (!Array.isArray(path?.points) || path.points.length < 2 || !topologySegments.length) {
        return false;
      }

      const boundaryTolerance = Math.max(0.15, Math.min(
        0.35,
        Math.max(
          Math.min(toNumber(topologyGeometry?.bounds?.width, 0), toNumber(topologyGeometry?.bounds?.height, 0)) * 0.01,
          0.15,
        ),
      ));
      const endpointTolerance = Math.max(0.15, boundaryTolerance * 0.75);
      const relaxedDuplicateTolerance = Math.max(0.9, Math.min(1.1, boundaryTolerance * 3.5));
      const probePoints = [];
      for (let index = 0; index < path.points.length; index += 1) {
        probePoints.push(path.points[index]);
        if (index > 0) {
          const start = path.points[index - 1];
          const end = path.points[index];
          probePoints.push({
            x: (start.x + end.x) / 2,
            y: (start.y + end.y) / 2,
          });
        }
      }

      const minDistanceToBoundary = (point) => Math.min(...topologySegments.map((segment) => distancePointToSegment(point, segment.start, segment.end)));
      const probeDistances = probePoints.map((point) => minDistanceToBoundary(point));
      if (probeDistances.every((distance) => distance <= boundaryTolerance)) {
        return true;
      }

      const startDistance = minDistanceToBoundary(path.points[0]);
      const endDistance = minDistanceToBoundary(path.points[path.points.length - 1]);
      const bounds = getBoundingBox(path.points);
      let pathLength = 0;
      for (let index = 1; index < path.points.length; index += 1) {
        pathLength += Math.hypot(
          path.points[index].x - path.points[index - 1].x,
          path.points[index].y - path.points[index - 1].y,
        );
      }

      return startDistance <= endpointTolerance
        && endDistance <= endpointTolerance
        && probeDistances.every((distance) => distance <= relaxedDuplicateTolerance)
        && Math.max(bounds.width, bounds.height) <= relaxedDuplicateTolerance * 3
        && pathLength <= relaxedDuplicateTolerance * 5;
    };

    const rawOpenPaths = rawGeometry.paths.filter((path) => !path.closed
      && Array.isArray(path.points)
      && path.points.length > 0
      && !pathCoveredByTopologyBoundary(path));
    if (!rawOpenPaths.length) {
      return topologyGeometry;
    }

    const mergedPaths = [
      ...(Array.isArray(topologyGeometry.paths) ? topologyGeometry.paths : []),
      ...rawOpenPaths,
    ];
    const allPoints = [
      ...(Array.isArray(topologyGeometry.outers) ? topologyGeometry.outers : []),
      ...(Array.isArray(topologyGeometry.holes) ? topologyGeometry.holes : []),
      ...rawOpenPaths.map((path) => path.points),
    ].flat();

    return {
      outer: topologyGeometry.outer,
      outers: topologyGeometry.outers,
      holes: topologyGeometry.holes,
      paths: mergedPaths,
      bounds: getBoundingBox(allPoints),
      renderMode: 'stroke',
    };
  };

  const decodeContourGeometry = (contour) => {
    const geometryRoot = contour?.geometry;
    const topologyGeometry = geometryRoot?.topology;
    const preferredSemanticGeometry = topologyGeometry && Array.isArray(topologyGeometry.r) && topologyGeometry.r.length > 0
      ? {
        ...geometryRoot,
        ...topologyGeometry,
      }
      : geometryRoot;
    const preferredGeometry = decodeSemanticGeometryCandidate(preferredSemanticGeometry, contour);
    if (topologyGeometry && Array.isArray(topologyGeometry.r) && topologyGeometry.r.length > 0) {
      const rawGeometry = Array.isArray(geometryRoot?.r) && geometryRoot.r.length > 0
        ? decodeSemanticGeometryCandidate(geometryRoot, contour)
        : null;
      const mergedGeometry = mergeTopologyWithRawHelperPaths(preferredGeometry, rawGeometry);
      if (mergedGeometry) {
        return mergedGeometry;
      }
    }

    if (preferredGeometry) {
      return preferredGeometry;
    }

    const outer = normalizePoints(contour?.outerContour);
    if (!outer.length) {
      return null;
    }
    const holes = normalizeHoles(contour?.holes);
    const allPoints = [outer, ...holes].flat();
    return {
      outer,
      outers: [outer],
      holes,
      paths: [{ points: outer, closed: true, isHole: false }, ...holes.map((hole) => ({ points: hole, closed: true, isHole: true }))],
      bounds: getBoundingBox(allPoints),
      renderMode: 'fill',
    };
  };

  const getBoundingBox = (points) => {
    if (!points.length) {
      return { minX: 0, minY: 0, maxX: 0, maxY: 0, width: 0, height: 0 };
    }
    const xs = points.map((point) => point.x);
    const ys = points.map((point) => point.y);
    const minX = Math.min(...xs);
    const maxX = Math.max(...xs);
    const minY = Math.min(...ys);
    const maxY = Math.max(...ys);
    return {
      minX,
      minY,
      maxX,
      maxY,
      width: maxX - minX,
      height: maxY - minY,
    };
  };

  const rotatePoint = (point, center, rotationDeg) => {
    const radian = toNumber(rotationDeg, 0) * Math.PI / 180;
    const dx = point.x - center.x;
    const dy = point.y - center.y;
    return {
      x: Math.cos(radian) * dx - Math.sin(radian) * dy + center.x,
      y: Math.sin(radian) * dx + Math.cos(radian) * dy + center.y,
    };
  };

  const normalizeHoles = (holes) => Array.isArray(holes)
    ? holes.map((hole) => normalizePoints(Array.isArray(hole?.points) ? hole.points : hole)).filter((points) => points.length > 0)
    : [];

  const getViewSide = (editorState) => (String(editorState?.viewSide || '').toLowerCase() === 'back' ? 'back' : 'front');

  const getPose = (editorState, part) => {
    if (typeof global.ResultEditor?.getRawPose === 'function') {
      return global.ResultEditor.getRawPose(part, getViewSide(editorState));
    }
    return part?.raw?.front || part?.raw || part;
  };

  const resolveContourGeometry = (editorState, part) => {
    const contourKey = normalizeContourKey(part?.contourId ?? part?.contour_id ?? part?.raw?.contourId ?? part?.raw?.contour_id);
    const contour = contourKey ? editorState.contours?.get?.(contourKey) : null;
    const sourceGeometry = decodeContourGeometry(contour);
    if (!sourceGeometry) {
      return null;
    }
    const sourceOuters = Array.isArray(sourceGeometry.outers) && sourceGeometry.outers.length
      ? sourceGeometry.outers
      : [sourceGeometry.outer].filter(Boolean);
    const sourcePaths = Array.isArray(sourceGeometry.paths) && sourceGeometry.paths.length
      ? sourceGeometry.paths
      : [
        ...sourceOuters.map((outer) => ({ points: outer, closed: true, isHole: false })),
        ...(sourceGeometry.holes || []).map((hole) => ({ points: hole, closed: true, isHole: true })),
      ];
    const { holes, bounds: sourceBounds } = sourceGeometry;
    const datum = {
      x: sourceBounds.minX,
      y: sourceBounds.minY,
    };
    const pose = getPose(editorState, part);
    const rotation = ((toNumber(pose.rotation ?? part.rotation, 0) % 360) + 360) % 360;
    const viewSide = getViewSide(editorState);
    const flipY = viewSide === 'back';
    const mirrorY = (points) => flipY
      ? points.map((p) => ({ x: p.x, y: 2 * datum.y - p.y }))
      : points;
    const mirroredOuters = sourceOuters.map((outer) => mirrorY(outer));
    const mirroredHoles = (holes || []).map((hole) => mirrorY(hole));
    const mirroredPaths = sourcePaths.map((path) => ({ ...path, points: mirrorY(path.points) }));
    const rotatedOuters = mirroredOuters.map((outer) => outer.map((point) => rotatePoint(point, datum, rotation)));
    const rotatedHoles = mirroredHoles.map((hole) => hole.map((point) => rotatePoint(point, datum, rotation)));
    const rotatedPaths = mirroredPaths.map((path) => ({
      ...path,
      points: path.points.map((point) => rotatePoint(point, datum, rotation)),
    }));
    const anchorX = toNumber(pose.x ?? part.x, 0);
    const anchorY = toNumber(pose.y ?? part.y, 0);
    const offsetX = anchorX - datum.x;
    const offsetY = anchorY - datum.y;
    const translate = (point) => ({ x: point.x + offsetX, y: point.y + offsetY });
    const boardOuters = rotatedOuters.map((outer) => outer.map(translate));
    const boardHoles = rotatedHoles.map((hole) => hole.map(translate));
    const boardPaths = rotatedPaths.map((path) => ({
      ...path,
      points: path.points.map(translate),
    }));
    const allPoints = [...boardOuters, ...boardHoles, ...boardPaths.map((path) => path.points)].flat();
    return {
      outer: boardOuters[0],
      outers: boardOuters,
      holes: boardHoles,
      paths: boardPaths,
      bounds: getBoundingBox(allPoints),
      renderMode: sourceGeometry.renderMode || 'fill',
    };
  };

  const addPolygonPath = (context, points, viewport, boardHeight, shouldClose = true) => {
    if (!points.length) {
      return;
    }
    const firstPoint = toCanvasPoint(viewport, boardHeight, points[0]);
    context.moveTo(firstPoint.x, firstPoint.y);
    for (let index = 1; index < points.length; index += 1) {
      const point = toCanvasPoint(viewport, boardHeight, points[index]);
      context.lineTo(point.x, point.y);
    }
    if (shouldClose) {
      context.closePath();
    }
  };

  const drawContourPart = (context, viewport, boardHeight, geometry, fillStyle, strokeStyle) => {
    const isStrokeOnly = geometry.renderMode === 'stroke';
    const contourStrokeStyle = strokeStyle;
    const contourLineWidth = isStrokeOnly ? 1.2 : 1.5;
    const outerPolygons = Array.isArray(geometry.outers) && geometry.outers.length
      ? geometry.outers
      : [geometry.outer].filter(Boolean);
    const pathEntries = Array.isArray(geometry.paths) && geometry.paths.length
      ? geometry.paths
      : [
        ...outerPolygons.map((outer) => ({ points: outer, closed: true, isHole: false })),
        ...geometry.holes.map((hole) => ({ points: hole, closed: true, isHole: true })),
      ];

    if (geometry.renderMode !== 'stroke' && outerPolygons.length) {
      context.save();
      context.beginPath();
      outerPolygons.forEach((outer) => addPolygonPath(context, outer, viewport, boardHeight, true));
      geometry.holes.forEach((hole) => addPolygonPath(context, hole, viewport, boardHeight, true));
      context.fillStyle = fillStyle;
      context.strokeStyle = contourStrokeStyle;
      context.lineWidth = contourLineWidth;
      context.lineJoin = 'round';
      context.lineCap = 'round';
      context.fill('evenodd');
      context.stroke();
      context.restore();

      geometry.holes.forEach((hole) => {
        context.save();
        context.beginPath();
        addPolygonPath(context, hole, viewport, boardHeight, true);
        context.fillStyle = 'rgba(255, 255, 255, 0.96)';
        context.strokeStyle = '#f08d54';
        context.lineWidth = 1.5;
        context.setLineDash([4, 3]);
        context.fill();
        context.stroke();
        context.restore();
      });
    }

    context.save();
    context.beginPath();
    pathEntries.forEach((path) => addPolygonPath(context, path.points, viewport, boardHeight, Boolean(path.closed)));
    context.strokeStyle = contourStrokeStyle;
    context.lineWidth = contourLineWidth;
    context.lineJoin = 'round';
    context.lineCap = 'round';
    context.stroke();
    context.restore();
  };

  const pointInPolygon = (point, polygon) => {
    let inside = false;
    for (let index = 0, previous = polygon.length - 1; index < polygon.length; previous = index, index += 1) {
      const currentX = polygon[index].x;
      const currentY = polygon[index].y;
      const previousX = polygon[previous].x;
      const previousY = polygon[previous].y;
      const intersects = ((currentY > point.y) !== (previousY > point.y))
        && (point.x < ((previousX - currentX) * (point.y - currentY)) / ((previousY - currentY) || 1e-9) + currentX);
      if (intersects) {
        inside = !inside;
      }
    }
    return inside;
  };

  const isPointInPart = (editorState, part, point) => {
    const geometry = resolveContourGeometry(editorState, part);
    if (!geometry) {
      return point.x >= part.x
        && point.y >= part.y
        && point.x <= part.x + part.width
        && point.y <= part.y + part.height;
    }
    if (geometry.renderMode === 'stroke' || !Array.isArray(geometry.outers) || !geometry.outers.length) {
      return point.x >= geometry.bounds.minX
        && point.y >= geometry.bounds.minY
        && point.x <= geometry.bounds.maxX
        && point.y <= geometry.bounds.maxY;
    }
    const outerPolygons = Array.isArray(geometry.outers) && geometry.outers.length
      ? geometry.outers
      : [geometry.outer].filter(Boolean);
    const insideOuter = outerPolygons.some((outer) => pointInPolygon(point, outer));
    if (!insideOuter) {
      return false;
    }
    return !geometry.holes.some((hole) => pointInPolygon(point, hole));
  };

  const hashString = (value) => {
    const text = String(value || '');
    let hash = 0;
    for (let index = 0; index < text.length; index += 1) {
      hash = ((hash << 5) - hash) + text.charCodeAt(index);
      hash |= 0;
    }
    return Math.abs(hash);
  };

  const getPartPalette = (part, selected) => {
    const hue = hashString(part?.morderNo || part?.id) % 360;
    return selected
      ? {
          fill: `hsla(${hue}, 84%, 62%, 0.92)`,
          stroke: 'rgba(255, 255, 255, 0.94)',
          text: '#f7fbff',
        }
      : {
          fill: `hsla(${hue}, 70%, 56%, 0.86)`,
          stroke: `hsla(${(hue + 12) % 360}, 28%, 14%, 0.48)`,
          text: 'rgba(8, 15, 25, 0.88)',
        };
  };

  const escapeXml = (value) => String(value == null ? '' : value)
    .replaceAll('&', '&amp;')
    .replaceAll('<', '&lt;')
    .replaceAll('>', '&gt;')
    .replaceAll('"', '&quot;')
    .replaceAll("'", '&apos;');

  const pointToSvg = (point, boardHeight) => `${point.x.toFixed(3)} ${(boardHeight - point.y).toFixed(3)}`;

  const pathToSvgData = (points, boardHeight, closed) => {
    if (!Array.isArray(points) || !points.length) {
      return '';
    }
    const commands = [`M ${pointToSvg(points[0], boardHeight)}`];
    for (let index = 1; index < points.length; index += 1) {
      commands.push(`L ${pointToSvg(points[index], boardHeight)}`);
    }
    if (closed) {
      commands.push('Z');
    }
    return commands.join(' ');
  };

  const clampValue = (value, min, max) => Math.min(Math.max(value, min), max);

  const getPreviewPartLabelMetrics = (bounds, boardWidth, boardHeight) => {
    const boardShortest = Math.max(1, Math.min(boardWidth, boardHeight));
    const partWidth = Math.max(1, toNumber(bounds?.width, boardShortest));
    const partHeight = Math.max(1, toNumber(bounds?.height, boardShortest));
    const partShortest = Math.min(partWidth, partHeight);
    const radius = Math.min(
      clampValue(boardShortest * 0.04, 6, 14),
      clampValue(partShortest * 0.22, 6, 14),
    );
    return {
      radius,
      fontSize: clampValue(radius * 1.08, 6.5, 15),
      strokeWidth: clampValue(radius * 0.18, 1, 2.5),
    };
  };

  const getPreviewPartBounds = (part, geometry) => {
    if (geometry?.bounds) {
      return {
        minX: toNumber(geometry.bounds.minX, toNumber(part?.x, 0)),
        minY: toNumber(geometry.bounds.minY, toNumber(part?.y, 0)),
        width: Math.max(0, toNumber(geometry.bounds.width, 0)),
        height: Math.max(0, toNumber(geometry.bounds.height, 0)),
      };
    }
    return {
      minX: toNumber(part?.x, 0),
      minY: toNumber(part?.y, 0),
      width: Math.max(0, toNumber(part?.width, 0)),
      height: Math.max(0, toNumber(part?.height, 0)),
    };
  };

  // polylabel（最大内切圆中心 / pole of inaccessibility）。
  // 与 C++ svg_preview.cpp 的 choose_label_anchor 算法保持一致。
  // 返回 world 坐标 {x, y, dist}，dist 为该点到所有边的距离（最大内切半径）。
  const computeLabelPole = (outers, holes, radius) => {
    const outerList = Array.isArray(outers) ? outers : [];
    if (outerList.length === 0) {
      return null;
    }

    // 多个外轮廓取面积最大者
    const ringArea = (ring) => {
      let twice = 0;
      const n = ring.length;
      for (let i = 0, j = n - 1; i < n; j = i, i += 1) {
        twice += (ring[j].x * ring[i].y) - (ring[i].x * ring[j].y);
      }
      return Math.abs(twice) * 0.5;
    };
    let mainOuter = outerList[0];
    if (outerList.length > 1) {
      let bestArea = -1;
      for (const ring of outerList) {
        const area = ringArea(ring);
        if (area > bestArea) {
          bestArea = area;
          mainOuter = ring;
        }
      }
    }
    if (!Array.isArray(mainOuter) || mainOuter.length < 3) {
      return null;
    }

    // NaN 防御：过滤外轮廓中含 NaN/Inf 的顶点，杜绝脏数据污染结果。孔完全忽略。
    mainOuter = mainOuter.filter((p) => p && Number.isFinite(p.x) && Number.isFinite(p.y));

    // 清洗后有限点 < 3：无法构成多边形，回退到有限点包围盒中心（无有限点则 {0,0}）。
    if (mainOuter.length < 3) {
      if (mainOuter.length === 0) {
        return { x: 0, y: 0, dist: 0 };
      }
      let bx0 = Infinity;
      let by0 = Infinity;
      let bx1 = -Infinity;
      let by1 = -Infinity;
      for (const pt of mainOuter) {
        if (pt.x < bx0) bx0 = pt.x;
        if (pt.y < by0) by0 = pt.y;
        if (pt.x > bx1) bx1 = pt.x;
        if (pt.y > by1) by1 = pt.y;
      }
      return { x: (bx0 + bx1) / 2, y: (by0 + by1) / 2, dist: 0 };
    }

    const pointToSegmentSq = (px, py, a, b) => {
      const dx = b.x - a.x;
      const dy = b.y - a.y;
      const lenSq = dx * dx + dy * dy;
      let t = 0;
      if (lenSq > 0) {
        t = ((px - a.x) * dx + (py - a.y) * dy) / lenSq;
        t = Math.max(0, Math.min(1, t));
      }
      const cx = a.x + t * dx;
      const cy = a.y + t * dy;
      const ex = px - cx;
      const ey = py - cy;
      return ex * ex + ey * ey;
    };

    const inRing = (px, py, ring) => {
      let inside = false;
      const n = ring.length;
      for (let i = 0, j = n - 1; i < n; j = i, i += 1) {
        const ci = ring[i];
        const cj = ring[j];
        const intersects = ((ci.y > py) !== (cj.y > py))
          && (px < (cj.x - ci.x) * (py - ci.y) / ((cj.y - ci.y) || 1e-9) + ci.x);
        if (intersects) {
          inside = !inside;
        }
      }
      return inside;
    };

    // 点到外轮廓的带符号距离（内为正，外为负）。
    // 数值为到外轮廓边的最小距离，孔完全忽略：允许标签压在内部孔上。
    const pointToPolygon = (px, py) => {
      const inside = inRing(px, py, mainOuter);
      let minSq = Infinity;
      const no = mainOuter.length;
      for (let i = 0, j = no - 1; i < no; j = i, i += 1) {
        minSq = Math.min(minSq, pointToSegmentSq(px, py, mainOuter[j], mainOuter[i]));
      }
      const dist = Math.sqrt(minSq);
      return inside ? dist : -dist;
    };

    let minX = Infinity;
    let minY = Infinity;
    let maxX = -Infinity;
    let maxY = -Infinity;
    for (const pt of mainOuter) {
      if (pt.x < minX) minX = pt.x;
      if (pt.y < minY) minY = pt.y;
      if (pt.x > maxX) maxX = pt.x;
      if (pt.y > maxY) maxY = pt.y;
    }
    const width = maxX - minX;
    const height = maxY - minY;
    const cellSize = Math.min(width, height);
    if (!(cellSize > 0)) {
      return { x: minX, y: minY, dist: 0 };
    }
    const half = cellSize / 2;
    const precision = Math.max(1.0, (radius || 8) * 0.2);
    const SQRT2 = Math.SQRT2;

    const makeCell = (cx, cy, h) => {
      const d = pointToPolygon(cx, cy);
      return { x: cx, y: cy, half: h, dist: d, maxDist: d + h * SQRT2 };
    };

    // 简单二叉堆按 maxDist 取最大
    const heap = [];
    const push = (cell) => {
      heap.push(cell);
      let i = heap.length - 1;
      while (i > 0) {
        const parent = (i - 1) >> 1;
        if (heap[parent].maxDist >= heap[i].maxDist) break;
        const tmp = heap[parent];
        heap[parent] = heap[i];
        heap[i] = tmp;
        i = parent;
      }
    };
    const pop = () => {
      const top = heap[0];
      const last = heap.pop();
      if (heap.length > 0) {
        heap[0] = last;
        let i = 0;
        const n = heap.length;
        for (;;) {
          const l = 2 * i + 1;
          const r = 2 * i + 2;
          let largest = i;
          if (l < n && heap[l].maxDist > heap[largest].maxDist) largest = l;
          if (r < n && heap[r].maxDist > heap[largest].maxDist) largest = r;
          if (largest === i) break;
          const tmp = heap[largest];
          heap[largest] = heap[i];
          heap[i] = tmp;
          i = largest;
        }
      }
      return top;
    };

    for (let x = minX; x < maxX; x += cellSize) {
      for (let y = minY; y < maxY; y += cellSize) {
        push(makeCell(x + half, y + half, half));
      }
    }
    let best = makeCell(minX + width / 2, minY + height / 2, 0);
    while (heap.length > 0) {
      const cell = pop();
      if (cell.dist > best.dist) {
        best = cell;
      }
      if (cell.maxDist - best.dist <= precision) {
        continue;
      }
      const h = cell.half / 2;
      push(makeCell(cell.x - h, cell.y - h, h));
      push(makeCell(cell.x + h, cell.y - h, h));
      push(makeCell(cell.x - h, cell.y + h, h));
      push(makeCell(cell.x + h, cell.y + h, h));
    }

    // 【层2】结果校验：坐标/距离非有限才回退到有限点包围盒中心（正常件永不触发）。
    if (!Number.isFinite(best.x) || !Number.isFinite(best.y) || !Number.isFinite(best.dist)) {
      return { x: (minX + maxX) / 2, y: (minY + maxY) / 2, dist: 0 };
    }
    return { x: best.x, y: best.y, dist: best.dist };
  };

  const buildPreviewPartLabel = (part, geometry, boardWidth, boardHeight, displaySequence) => {
    const sequence = Math.round(toNumber(displaySequence, 0));
    if (!Number.isFinite(sequence) || sequence <= 0) {
      return '';
    }
    const bounds = getPreviewPartBounds(part, geometry);
    let { radius, fontSize, strokeWidth } = getPreviewPartLabelMetrics(bounds, boardWidth, boardHeight);
    const baseRadius = radius;
    const baseFontSize = fontSize;
    const baseStrokeWidth = strokeWidth;

    // polylabel：编号放在外轮廓内部离所有边最远的点（不压本件主轮廓）
    let labelWorldX = (bounds.minX + bounds.maxX) / 2;
    let labelWorldY = (bounds.minY + bounds.maxY) / 2;
    const outers = Array.isArray(geometry?.outers) ? geometry.outers : [];
    const holes = Array.isArray(geometry?.holes) ? geometry.holes : [];
    if (outers.length > 0) {
      const pole = computeLabelPole(outers, holes, radius);
      // 仅当极点坐标有限时采用，否则保留 bounds 中心默认值
      if (pole && Number.isFinite(pole.x) && Number.isFinite(pole.y)) {
        labelWorldX = pole.x;
        labelWorldY = pole.y;
        // 缩圆规则：正常件用基础半径（与其他件一致）；仅当外轮廓内切半径比基础半径还小的
        // 极窄件，才缩到内切半径 R，保证圆落在外轮廓内不压线。
        if (Number.isFinite(pole.dist) && pole.dist > 0 && pole.dist < radius) {
          radius = pole.dist;
          fontSize = clampValue(radius * 1.08, 6.5, 15.0);
          strokeWidth = clampValue(radius * 0.18, 1.0, 2.5);
        }
      }
    }

    // 【层3】emit 末端保险：坐标/半径任一非有限 → 用 bounds 中心（走同样的 Y 翻转）+ 原始度量。
    if (!Number.isFinite(labelWorldX) || !Number.isFinite(labelWorldY) || !Number.isFinite(radius)) {
      labelWorldX = (bounds.minX + bounds.maxX) / 2;
      labelWorldY = (bounds.minY + bounds.maxY) / 2;
      radius = baseRadius;
      fontSize = baseFontSize;
      strokeWidth = baseStrokeWidth;
    }

    const anchorX = clampValue(labelWorldX, radius + 1.5, Math.max(radius + 1.5, boardWidth - radius - 1.5));
    const anchorY = clampValue(boardHeight - labelWorldY, radius + 1.5, Math.max(radius + 1.5, boardHeight - radius - 1.5));
    return [
      `<g class="part-preview-label" aria-hidden="true">`,
      `<circle cx="${anchorX.toFixed(3)}" cy="${anchorY.toFixed(3)}" r="${radius.toFixed(3)}" fill="#2958df" stroke="#ffffff" stroke-width="${strokeWidth.toFixed(3)}"/>`,
      `<text x="${anchorX.toFixed(3)}" y="${anchorY.toFixed(3)}" fill="#f8fbff" font-family="Segoe UI, Microsoft YaHei, sans-serif" font-size="${fontSize.toFixed(3)}" font-weight="700" text-anchor="middle" dominant-baseline="middle">${escapeXml(String(sequence))}</text>`,
      '</g>',
    ].join('');
  };

  const buildSheetPreviewSvg = (editorState, sheet, side = 'front') => {
    if (!sheet) {
      return '';
    }
    const boardWidth = Math.max(1, toNumber(sheet.width, 0));
    const boardHeight = Math.max(1, toNumber(sheet.height, 0));
    const previewState = {
      ...editorState,
      viewSide: String(side || '').toLowerCase() === 'back' ? 'back' : 'front',
    };
    const marginLeft = Math.max(0, toNumber(sheet.marginLeft ?? sheet.raw?.marginLeft, 0));
    const marginRight = Math.max(0, toNumber(sheet.marginRight ?? sheet.raw?.marginRight, 0));
    const marginTop = Math.max(0, toNumber(sheet.marginTop ?? sheet.raw?.marginTop, 0));
    const marginBottom = Math.max(0, toNumber(sheet.marginBottom ?? sheet.raw?.marginBottom, 0));
    const usableArea = {
      x: marginLeft,
      y: marginBottom,
      width: Math.max(0, boardWidth - marginLeft - marginRight),
      height: Math.max(0, boardHeight - marginTop - marginBottom),
    };

    const sheetParts = Array.isArray(sheet.parts) ? sheet.parts : [];
    const geometryLookup = new Map();
    sheetParts.forEach((part) => {
      geometryLookup.set(part, resolveContourGeometry(previewState, part));
    });
    const partMarkup = sheetParts.map((part) => {
      const geometry = geometryLookup.get(part) || null;
      const displaySequence = part.seq;
      const palette = getPartPalette(part, false);
      const groupAttributes = [
        `data-part-seq="${escapeXml(String(displaySequence))}"`,
        `data-processing-seq="${escapeXml(String(displaySequence))}"`,
      ];
      if (part?.id) {
        groupAttributes.push(`data-part-id="${escapeXml(String(part.id))}"`);
      }
      if (part?.morderNo ?? part?.raw?.morder_no) {
        groupAttributes.push(`data-morder="${escapeXml(String(part.morderNo ?? part.raw?.morder_no))}"`);
      }
      if (geometry) {
        const pathEntries = Array.isArray(geometry.paths) && geometry.paths.length
          ? geometry.paths
          : [
            ...(Array.isArray(geometry.outers) ? geometry.outers : []).map((outer) => ({ points: outer, closed: true })),
            ...(Array.isArray(geometry.holes) ? geometry.holes : []).map((hole) => ({ points: hole, closed: true })),
          ];
        if (geometry.renderMode === 'stroke') {
          const strokeMarkup = pathEntries
            .map((path) => `<path d="${escapeXml(pathToSvgData(path.points, boardHeight, Boolean(path.closed)))}" fill="none" stroke="rgba(53,104,151,0.95)" stroke-width="0.8" stroke-linejoin="round" stroke-linecap="round"/>`)
            .join('');
          return `<g ${groupAttributes.join(' ')}>${strokeMarkup}${buildPreviewPartLabel(part, geometry, boardWidth, boardHeight, displaySequence)}</g>`;
        }
        const fillPath = [
          ...(Array.isArray(geometry.outers) ? geometry.outers : []).map((outer) => pathToSvgData(outer, boardHeight, true)),
          ...(Array.isArray(geometry.holes) ? geometry.holes : []).map((hole) => pathToSvgData(hole, boardHeight, true)),
        ].filter(Boolean).join(' ');
        return [
          `<g ${groupAttributes.join(' ')}>` ,
          `<path d="${escapeXml(fillPath)}" fill="${escapeXml(palette.fill)}" fill-rule="evenodd" stroke="${escapeXml(palette.stroke)}" stroke-width="0.8" stroke-linejoin="round" stroke-linecap="round"/>`,
          buildPreviewPartLabel(part, geometry, boardWidth, boardHeight, displaySequence),
          '</g>',
        ].join('');
      }
      const x = toNumber(part.x, 0);
      const y = boardHeight - toNumber(part.y, 0) - toNumber(part.height, 0);
      const width = Math.max(0, toNumber(part.width, 0));
      const height = Math.max(0, toNumber(part.height, 0));
      return [
        `<g ${groupAttributes.join(' ')}>` ,
        `<rect x="${x.toFixed(3)}" y="${y.toFixed(3)}" width="${width.toFixed(3)}" height="${height.toFixed(3)}" fill="${escapeXml(palette.fill)}" stroke="${escapeXml(palette.stroke)}" stroke-width="0.8"/>`,
        buildPreviewPartLabel(part, {
          bounds: {
            minX: x,
            minY: toNumber(part.y, 0),
            width,
            height: Math.max(0, toNumber(part.height, 0)),
          },
        }, boardWidth, boardHeight, displaySequence),
        '</g>',
      ].join('');
    }).join('');

    const usableY = boardHeight - usableArea.y - usableArea.height;
    return [
      `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 ${boardWidth.toFixed(3)} ${boardHeight.toFixed(3)}" preserveAspectRatio="xMidYMid meet" role="img" aria-label="${escapeXml(sheet.sheetId || 'sheet-preview')}">`,
      '<rect width="100%" height="100%" fill="#0f1824"/>',
      `<rect x="0" y="0" width="${boardWidth.toFixed(3)}" height="${boardHeight.toFixed(3)}" fill="#edf1f5" stroke="rgba(13,22,35,0.55)" stroke-width="0.8"/>`,
      usableArea.width > 0 && usableArea.height > 0
        ? `<rect x="${usableArea.x.toFixed(3)}" y="${usableY.toFixed(3)}" width="${usableArea.width.toFixed(3)}" height="${usableArea.height.toFixed(3)}" fill="rgba(255,255,255,0.82)" stroke="rgba(88,133,164,0.9)" stroke-width="0.7" stroke-dasharray="3 2"/>`
        : '',
      '<g>',
      partMarkup,
      '</g>',
      '</svg>',
    ].join('');
  };

  const getActiveSheet = (editorState) => {
    if (!editorState?.activeSheetId) {
      return null;
    }
    return editorState.sheets?.get?.(editorState.activeSheetId) || null;
  };

  const getSheetUsableArea = (editorState, boardWidth, boardHeight) => {
    const sheet = getActiveSheet(editorState);
    const marginLeft = Math.max(0, toNumber(sheet?.marginLeft ?? sheet?.raw?.marginLeft, 0));
    const marginRight = Math.max(0, toNumber(sheet?.marginRight ?? sheet?.raw?.marginRight, 0));
    const marginTop = Math.max(0, toNumber(sheet?.marginTop ?? sheet?.raw?.marginTop, 0));
    const marginBottom = Math.max(0, toNumber(sheet?.marginBottom ?? sheet?.raw?.marginBottom, 0));
    const width = Math.max(0, boardWidth - marginLeft - marginRight);
    const height = Math.max(0, boardHeight - marginTop - marginBottom);
    return {
      x: marginLeft,
      y: marginBottom,
      width,
      height,
    };
  };

  const getGridStep = (boardWidth, boardHeight, zoom) => {
    const scale = Math.max(0.05, toNumber(zoom, 1));
    const longestSide = Math.max(1, toNumber(boardWidth, 0), toNumber(boardHeight, 0));
    const desiredStep = longestSide / 24;
    const candidates = [10, 20, 50, 100, 200, 500];
    const orderedCandidates = [...candidates].sort((left, right) => Math.abs(left - desiredStep) - Math.abs(right - desiredStep));

    for (const candidate of orderedCandidates) {
      if (candidate * scale >= 24) {
        return candidate;
      }
    }

    return orderedCandidates[orderedCandidates.length - 1];
  };

  const drawBoardGrid = (context, viewport, boardWidth, boardHeight) => {
    const gridStep = getGridStep(boardWidth, boardHeight, viewport?.zoom);
    const minorStroke = 'rgba(58, 88, 118, 0.08)';
    const majorStroke = 'rgba(58, 88, 118, 0.16)';

    context.save();
    context.lineWidth = 1;

    for (let worldX = 0, index = 0; worldX <= boardWidth + 0.001; worldX += gridStep, index += 1) {
      const canvasX = toCanvasX(viewport, worldX);
      context.strokeStyle = index % 5 === 0 ? majorStroke : minorStroke;
      context.beginPath();
      context.moveTo(canvasX, toCanvasY(viewport, boardHeight, 0));
      context.lineTo(canvasX, toCanvasY(viewport, boardHeight, boardHeight));
      context.stroke();
    }

    for (let worldY = 0, index = 0; worldY <= boardHeight + 0.001; worldY += gridStep, index += 1) {
      const canvasY = toCanvasY(viewport, boardHeight, worldY);
      context.strokeStyle = index % 5 === 0 ? majorStroke : minorStroke;
      context.beginPath();
      context.moveTo(toCanvasX(viewport, 0), canvasY);
      context.lineTo(toCanvasX(viewport, boardWidth), canvasY);
      context.stroke();
    }

    context.restore();
  };

  const drawBoard = (context, viewport, boardWidth, boardHeight, usableArea) => {
    const boardX = toCanvasX(viewport, 0);
    const boardY = toCanvasY(viewport, boardHeight, boardHeight);
    const boardDrawWidth = boardWidth * viewport.zoom;
    const boardDrawHeight = boardHeight * viewport.zoom;

    context.save();
    context.fillStyle = '#edf1f5';
    context.strokeStyle = 'rgba(13, 22, 35, 0.55)';
    context.lineWidth = 1.2;
    context.fillRect(boardX, boardY, boardDrawWidth, boardDrawHeight);

    if (usableArea.width > 0 && usableArea.height > 0) {
      const usableX = toCanvasX(viewport, usableArea.x);
      const usableY = toCanvasY(viewport, boardHeight, usableArea.y + usableArea.height);
      const usableDrawWidth = usableArea.width * viewport.zoom;
      const usableDrawHeight = usableArea.height * viewport.zoom;
      context.fillStyle = 'rgba(255, 255, 255, 0.78)';
      context.strokeStyle = 'rgba(88, 133, 164, 0.9)';
      context.lineWidth = 1.1;
      context.fillRect(usableX, usableY, usableDrawWidth, usableDrawHeight);
      context.strokeRect(usableX, usableY, usableDrawWidth, usableDrawHeight);
    }

    drawBoardGrid(context, viewport, boardWidth, boardHeight);

    context.strokeRect(boardX, boardY, boardDrawWidth, boardDrawHeight);
    context.restore();
  };

  const drawPartLabel = (context, viewport, boardHeight, part, bounds, textColor, outers, holes) => {
    const label = part.morderNo || part.id;
    let labelWorldX = (bounds.minX + bounds.maxX) / 2;
    let labelWorldY = (bounds.minY + bounds.maxY) / 2;

    // polylabel：标签放在外轮廓内部离所有边最远的点（不压本件主轮廓）
    if (Array.isArray(outers) && outers.length > 0) {
      const pole = computeLabelPole(outers, Array.isArray(holes) ? holes : [], 8);
      // 仅当极点坐标有限时采用，否则保留上面的 bounds 中心默认值，防止 NaN 覆盖
      if (pole && Number.isFinite(pole.x) && Number.isFinite(pole.y)) {
        labelWorldX = pole.x;
        labelWorldY = pole.y;
      }
    }

    const origin = toCanvasPoint(viewport, boardHeight, { x: labelWorldX, y: labelWorldY });
    const labelX = origin.x;
    const labelY = origin.y;
    context.save();
    context.fillStyle = 'rgba(7, 13, 22, 0.26)';
    context.fillRect(labelX - 4, labelY - 12, Math.max(44, label.length * 7.2), 18);
    context.fillStyle = textColor;
    context.font = '12px sans-serif';
    context.fillText(label, labelX, labelY + 1);
    context.restore();
  };

  const drawHighlightOutline = (context, viewport, boardHeight, geometry) => {
    const outerPolygons = Array.isArray(geometry.outers) && geometry.outers.length
      ? geometry.outers
      : [geometry.outer].filter(Boolean);
    const allPaths = Array.isArray(geometry.paths) && geometry.paths.length
      ? geometry.paths
      : [
        ...outerPolygons.map((outer) => ({ points: outer, closed: true })),
        ...((geometry.holes || []).map((hole) => ({ points: hole, closed: true }))),
      ];
    if (!allPaths.length) {
      return;
    }
    context.beginPath();
    allPaths.forEach((path) => addPolygonPath(context, path.points, viewport, boardHeight, Boolean(path.closed)));
    context.stroke();
  };

  const render = (editorState, canvas) => {
    const targetCanvas = canvas || global.document.getElementById('editorCanvas');
    if (!targetCanvas) {
      throw new Error('canvas not found');
    }
    const context = targetCanvas.getContext('2d');
    const viewport = editorState.viewport || { zoom: 1, offsetX: 0, offsetY: 0 };
    const dpr = Math.max(1, toNumber(viewport.devicePixelRatio ?? global.devicePixelRatio, 1));
    const width = (targetCanvas.width || 800) / dpr;
    const height = (targetCanvas.height || 600) / dpr;
    const boardWidth = editorState.board.width || width;
    const boardHeight = editorState.board.height || height;
    const usableArea = getSheetUsableArea(editorState, boardWidth, boardHeight);

    if (typeof context.setTransform === 'function') {
      context.setTransform(dpr, 0, 0, dpr, 0, 0);
    }
    context.clearRect(0, 0, width, height);
    drawBoard(context, viewport, boardWidth, boardHeight, usableArea);

    const drawPart = (part) => {
      const selected = part.selected || editorState.selectedPartId === part.id;
      const geometry = resolveContourGeometry(editorState, part);
      const palette = getPartPalette(part, selected);
      if (geometry) {
        drawContourPart(context, viewport, boardHeight, geometry, palette.fill, palette.stroke);
        if (selected) {
          context.save();
          context.strokeStyle = 'rgba(255, 230, 0, 0.9)';
          context.lineWidth = 3;
          drawHighlightOutline(context, viewport, boardHeight, geometry);
          context.restore();
        }
      } else {
        const drawX = toCanvasX(viewport, part.x);
        const drawY = toCanvasY(viewport, boardHeight, part.y + part.height);
        const drawWidth = part.width * viewport.zoom;
        const drawHeight = part.height * viewport.zoom;
        context.fillStyle = palette.fill;
        context.fillRect(drawX, drawY, drawWidth, drawHeight);
        context.strokeStyle = palette.stroke;
        context.lineWidth = selected ? 2.5 : 1.4;
        context.strokeRect(drawX, drawY, drawWidth, drawHeight);
        if (selected) {
          context.save();
          context.strokeStyle = 'rgba(255, 230, 0, 0.9)';
          context.lineWidth = 3;
          context.strokeRect(drawX - 2, drawY - 2, drawWidth + 4, drawHeight + 4);
          context.restore();
        }
      }
      const labelBounds = geometry?.bounds || {
        minX: part.x,
        maxX: part.x + part.width,
        minY: part.y,
        maxY: part.y + part.height,
      };
      if (!geometry || geometry.renderMode !== 'stroke') {
        const outers = geometry?.outers || [];
        const holes = geometry?.holes || [];
        drawPartLabel(context, viewport, boardHeight, part, labelBounds, palette.text, outers, holes);
      }
    };

    const parts = editorState.parts || [];
    for (const part of parts) {
      if (!(part.selected || editorState.selectedPartId === part.id)) {
        drawPart(part);
      }
    }
    for (const part of parts) {
      if (part.selected || editorState.selectedPartId === part.id) {
        drawPart(part);
      }
    }

    return { width, height, parts: parts.length };
  };

  global.ResultEditor = global.ResultEditor || {};
  global.ResultEditor.buildSheetPreviewSvg = buildSheetPreviewSvg;
  global.ResultEditor.resolveContourGeometry = resolveContourGeometry;
  global.ResultEditor.isPointInPart = isPointInPart;
  global.ResultEditor.render = render;
})(globalThis);
