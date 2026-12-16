#include "entity_intersect_truncate.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <limits>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace contour
{

  namespace
  {

    using common::semantic_contour::kPi;
    using common::semantic_contour::primitive_to_points;
    using common::semantic_contour::same_point;

    /*-- ============================================================
     *   基础向量数学（无外部依赖）
     * ============================================================ */

    inline Point  add(const Point& a, const Point& b) { return {a.x + b.x, a.y + b.y}; }
    inline Point  sub(const Point& a, const Point& b) { return {a.x - b.x, a.y - b.y}; }
    inline Point  mul(const Point& a, double s) { return {a.x * s, a.y * s}; }
    inline double dot(const Point& a, const Point& b) { return a.x * b.x + a.y * b.y; }
    /*-- perpDot（二维叉积）：>0 v 在 u 的左侧（CCW），<0 右侧，0 共线 --*/
    inline double perp_dot(const Point& u, const Point& v) { return u.x * v.y - u.y * v.x; }
    inline double dist_sq(const Point& a, const Point& b)
    {
      const double dx = a.x - b.x, dy = a.y - b.y;
      return dx * dx + dy * dy;
    }
    inline double dist(const Point& a, const Point& b) { return std::sqrt(dist_sq(a, b)); }
    inline double length(const Point& v) { return std::hypot(v.x, v.y); }
    inline Point  normalize(const Point& v)
    {
      const double L = length(v);
      if (L <= 1e-15)
        return {0.0, 0.0};
      return {v.x / L, v.y / L};
    }

    /*-- 角度归一到 [-π, π] --*/
    inline double normalize_radians(double a)
    {
      while (a > kPi)
        a -= 2.0 * kPi;
      while (a < -kPi)
        a += 2.0 * kPi;
      return a;
    }

    /*-- 由 bulge 符号决定的有向扫掠角（绝对值 < 2π，弧段单段始终 < 2π） --*/
    inline double bulge_sweep(double bulge) { return 4.0 * std::atan(std::abs(bulge)); }

    /*-- 计算 point 相对圆心 center 的角度（atan2，范围 (-π, π]） --*/
    inline double angle_of(const Point& center, const Point& point)
    {
      return std::atan2(point.y - center.y, point.x - center.x);
    }

    /*-- 判定角度 θ 是否落在以 center 为圆心、起止角为 a_start/a_end、bulge 定方向的弧段扫掠区间内。
     *   bulge>0 表示 CCW，sweep ∈ (0, 2π)；bulge<0 表示 CW（sweep 为负）。
     *   实现：把 θ 归一到与起点同基准，按方向判断落入扫掠角范围。 --*/
    bool angle_within_arc_sweep(const Point& center, const Point& a_start, const Point& a_end,
                                double bulge, const Point& point, double tol = 1e-9)
    {
      if (std::abs(bulge) <= 1e-12) {
        /*-- 直线退化为弧：仅端点匹配 --*/
        return same_point(point, a_start) || same_point(point, a_end);
      }
      const double start          = angle_of(center, a_start);
      const double end            = angle_of(center, a_end);
      const double p              = angle_of(center, point);
      const bool   ccw            = bulge >= 0.0;
      /*-- 计算有向 sweep：从 start 到 end / start 到 p，按 ccw 方向归一到 (0, 2π] --*/
      auto         directed_delta = [&](double from, double to) {
        double d = to - from;
        if (ccw) {
          while (d < 0.0)
            d += 2.0 * kPi;
        } else {
          while (d > 0.0)
            d -= 2.0 * kPi;
        }
        return d;
      };
      const double sweep = directed_delta(start, end);
      const double sp    = directed_delta(start, p);
      if (ccw) {
        return sp >= -tol && sp <= sweep + tol;
      } else {
        return sp <= tol && sp >= sweep - tol;
      }
    }

    /*-- 由 SegArc（起止点 + bulge）反求圆心与半径。
     *   公式：r = chord·(1+b²)/(4|b|)，圆心在弦中垂线上、偏移 chord·(1-b²)/(4b)。
     *   bulge=0 时返回 false（视为直线）。 --*/
    bool arc_radius_and_center(const Point& start, const Point& end, double bulge,
                               Point* out_center, double* out_radius)
    {
      if (std::abs(bulge) <= 1e-12)
        return false;
      const double chord = dist(start, end);
      if (chord <= 1e-15)
        return false;
      const double b2     = bulge * bulge;
      const double radius = chord * (1.0 + b2) / (4.0 * std::abs(bulge));
      const Point  mid{(start.x + end.x) * 0.5, (start.y + end.y) * 0.5};
      const Point  dir{end.x - start.x, end.y - start.y};
      const Point  normal{-dir.y / chord, dir.x / chord};  // 单位法向（左侧）
      /*-- center_offset 的符号由 bulge 决定：bulge>0 CCW 圆心在弦左侧（normal 同向） --*/
      const double center_offset = chord * (1.0 - b2) / (4.0 * bulge);
      *out_center = {mid.x + normal.x * center_offset, mid.y + normal.y * center_offset};
      *out_radius = radius;
      return true;
    }

    /*-- 稳定二次方程 ax² + bx + c = 0 求解（避免大数相消）。
     *   返回根数与根值。q 按 b 符号选取避免减同近号。 --*/
    int quadratic_solutions(double a, double b, double c, double out[2])
    {
      if (std::abs(a) <= 1e-15) {
        if (std::abs(b) <= 1e-15)
          return 0;
        out[0] = -c / b;
        return 1;
      }
      const double disc = b * b - 4.0 * a * c;
      if (disc < 0.0) {
        if (disc > -1e-12) {  // 数值零根
          out[0] = -b / (2.0 * a);
          return 1;
        }
        return 0;
      }
      const double sq = std::sqrt(disc);
      /*-- 按 b 符号选择 q = -(b + sign(b)·sqrt(disc))，避免相消 --*/
      const double q  = -(b >= 0.0 ? b + sq : b - sq);
      out[0]          = q / (2.0 * a);
      if (sq <= 1e-15)
        return 1;
      out[1] = (2.0 * c) / q;
      return 2;
    }

    /*-- ============================================================
     *   中间统一态：SegArc + TaggedSeg
     * ============================================================ */

    struct SegArc {
      Point  start{};
      Point  end{};
      double bulge = 0.0;  // 0 = 直线
    };

    struct TaggedSeg {
      SegArc seg;
      int    entity     = -1;     // 源 ParsedContourPath 序号
      int    segIdx     = -1;     // 源图元内段序号（前向映射后稳定）
      char   origin     = 'L';    // 源 primitive tag: L/A/C/P/LW/E/S
      int    originPrim = -1;     // 在所属 entity 的 primitives 数组中的下标（反向映射用）
      bool   dead       = false;  // 标记被重叠处理删除
      /*-- 子段级死区间（沿段 param 闭区间 [lo,hi]）。
       *   仅同向部分重叠时填入 drop 段的公共子段区间。
       *   apply_cuts 切分后，子段 param 范围与任一 deadSpan 相交 → 该子段 dead=true，
       *   从而只杀公共子段、保留 drop 的非重叠首/尾。 --*/
      std::vector<std::pair<double, double>> deadSpans;
    };

    /*-- SegArc 的 AABB --*/
    struct BBox {
      double minx = std::numeric_limits<double>::infinity();
      double miny = std::numeric_limits<double>::infinity();
      double maxx = -std::numeric_limits<double>::infinity();
      double maxy = -std::numeric_limits<double>::infinity();
    };

    BBox seg_bbox(const SegArc& s)
    {
      BBox bb;
      bb.minx = std::min(s.start.x, s.end.x);
      bb.maxx = std::max(s.start.x, s.end.x);
      bb.miny = std::min(s.start.y, s.end.y);
      bb.maxy = std::max(s.start.y, s.end.y);
      /*-- 弧段需要把圆弧极值点纳入 AABB --*/
      if (std::abs(s.bulge) > 1e-12) {
        Point  c;
        double r = 0.0;
        if (arc_radius_and_center(s.start, s.end, s.bulge, &c, &r)) {
          const double start    = angle_of(c, s.start);
          const double end      = angle_of(c, s.end);
          const bool   ccw      = s.bulge >= 0.0;
          auto         in_sweep = [&](double ang) {
            return angle_within_arc_sweep(c, s.start, s.end, s.bulge,
                                          {c.x + r * std::cos(ang), c.y + r * std::sin(ang)});
          };
          /*-- 0/π/2/3π/2 的圆弧方向极值候选 --*/
          const double candidates[4] = {0.0, kPi / 2.0, kPi, -kPi / 2.0};
          for (const double ang : candidates) {
            if (!in_sweep(ang))
              continue;
            const double px = c.x + r * std::cos(ang);
            const double py = c.y + r * std::sin(ang);
            bb.minx         = std::min(bb.minx, px);
            bb.maxx         = std::max(bb.maxx, px);
            bb.miny         = std::min(bb.miny, py);
            bb.maxy         = std::max(bb.maxy, py);
          }
          (void)start;
          (void)end;
          (void)ccw;
        }
      }
      return bb;
    }

    bool bbox_overlap(const BBox& a, const BBox& b, double tol)
    {
      return !(a.maxx < b.minx - tol || b.maxx < a.minx - tol || a.maxy < b.miny - tol ||
               b.maxy < a.miny - tol);
    }

    /*-- ============================================================
     *   求交三件套 + 段段调度
     * ============================================================ */

    enum class SegSegKind { None, OnePoint, TwoPoints, SegmentOverlap, ArcOverlap };

    struct SegSegResult {
      SegSegKind kind = SegSegKind::None;
      Point      p1{};
      Point      p2{};       // kind=TwoPoints/SegmentOverlap/ArcOverlap 第二点
      double     tA1 = 0.0;  // 交点在 a 上的参数（直线=投影t，弧=角度delta比）
      double     tA2 = 0.0;
      double     tB1 = 0.0;
      double     tB2 = 0.0;
    };

    /*-- 直线-直线：参数化求解。
     *   返回 {None, OnePoint, Coincident(p1,p2)}。 --*/
    SegSegResult intr_line_line(const Point& u1, const Point& u2, const Point& v1, const Point& v2,
                                double tol, double same_point_tol = 1e-6)
    {
      SegSegResult r;
      const Point  du        = sub(u2, u1);
      const Point  dv        = sub(v2, v1);
      const double denom     = perp_dot(du, dv);
      const Point  w         = sub(v1, u1);
      /*-- 平行判定容差：denom 是面积 = |du||dv|sinθ。
       *   用相对容差 |denom| ≤ tol_rel · |du| · |dv|，再加绝对下限防退化。 --*/
      const double duL       = length(du);
      const double dvL       = length(dv);
      const double denom_tol = 1e-9 + 1e-9 * duL * dvL;
      if (std::abs(denom) > denom_tol) {
        /*-- 不平行：单交点。
         *   求 s,t 使 u1+s·du = v1+t·dv。两边叉乘 dv 得 s·(du×dv)=w×dv，
         *   两边叉乘 du 得 t·(du×dv)=w×du（注意符号）。 --*/
        const double s = perp_dot(w, dv) / denom;  // u1 + s·du
        const double t = perp_dot(w, du) / denom;  // v1 + t·dv
        if (s < -tol || s > 1.0 + tol || t < -tol || t > 1.0 + tol) {
          return r;  // None
        }
        r.kind = SegSegKind::OnePoint;
        r.p1   = {u1.x + s * du.x, u1.y + s * du.y};
        r.tA1  = s;
        r.tB1  = t;
        return r;
      }
      /*-- 平行：检查共线 --*/
      /*-- 共线容差：垂直距离 ≤ max(tol,1e-4)·max(1,|du|) —— 放宽以捕获曲线逼近偏差 --*/
      if (std::abs(perp_dot(du, w)) > std::max(tol, 1e-4) * std::max(1.0, length(du)) + 1e-9) {
        /*-- 仅近平行且不共线时，端点靠近线段才作为兜底单点交点。
         * 共线线段必须继续进入投影区间重叠判定，避免被错误降级为 OnePoint。 --*/
        const double proximity_tol = 1e-1;
        auto ep_near_seg = [&](const Point& pt, const Point& s0, const Point& s1, const Point& ds,
                               double dsL) -> bool {
          if (dsL <= 1e-15)
            return false;
          if (dist(pt, s0) < same_point_tol || dist(pt, s1) < same_point_tol)
            return false;
          const Point  w2    = sub(pt, s0);
          const double param = dot(w2, ds) / (dsL * dsL);
          if (param < 1e-2 || param > 1.0 - 1e-2)
            return false;
          const double perp_d = std::abs(perp_dot(ds, w2)) / dsL;
          if (perp_d >= proximity_tol)
            return false;
          r.kind = SegSegKind::OnePoint;
          r.p1   = add(s0, mul(ds, param));
          return true;
        };
        if (ep_near_seg(u1, v1, v2, dv, dvL) || ep_near_seg(u2, v1, v2, dv, dvL) ||
            ep_near_seg(v1, u1, u2, du, duL) || ep_near_seg(v2, u1, u2, du, duL))
          return r;
        return r;
      }
      /*-- 共线：把 v 端点投影到 du 上得到参数区间 [t0,t1]，求与 [0,1] 的重叠 --*/
      const double duL2 = dot(du, du);
      if (duL2 <= 1e-18)
        return r;
      auto   proj = [&](const Point& p) { return dot(sub(p, u1), du) / duL2; };
      double t0 = proj(v1), t1 = proj(v2);
      if (t0 > t1)
        std::swap(t0, t1);
      double a = std::max(0.0, t0);
      double b = std::min(1.0, t1);
      if (b - a < -tol)
        return r;  // 不重叠
      Point pa = {u1.x + a * du.x, u1.y + a * du.y};
      Point pb = {u1.x + b * du.x, u1.y + b * du.y};
      if (dist(pa, pb) <= tol) {
        r.kind = SegSegKind::OnePoint;
        r.p1   = pa;
        r.tA1  = a;
        r.tB1  = (a < 0.5) ? t0 : t1;  // 近似
        return r;
      }
      r.kind = SegSegKind::SegmentOverlap;
      r.p1   = pa;
      r.p2   = pb;
      r.tA1  = a;
      r.tA2  = b;
      r.tB1  = (a < 0.5) ? t0 : t1;  // v 上对应起参数（近似）
      r.tB2  = (b < 0.5) ? t0 : t1;
      return r;
    }

    /*-- 直线-圆：返回沿线段参数 t∈[0,1] 的交点。 --*/
    int intr_line_circle(const Point& p0, const Point& p1, const Point& center, double radius,
                         double tol, double out_t[2])
    {
      const Point  d = sub(p1, p0);
      const Point  f = sub(p0, center);
      const double a = dot(d, d);
      const double b = 2.0 * dot(f, d);
      const double c = dot(f, f) - radius * radius;
      double       roots[2];
      int          n = quadratic_solutions(a, b, c, roots);
      int          m = 0;
      for (int i = 0; i < n; ++i) {
        const double t = roots[i];
        if (t >= -tol && t <= 1.0 + tol) {
          const double tc = std::max(0.0, std::min(1.0, t));
          out_t[m++]      = tc;
        }
      }
      /*-- 去除数值重复 --*/
      if (m == 2 && std::abs(out_t[0] - out_t[1]) < 1e-12)
        m = 1;
      return m;
    }

    /*-- 圆-圆：Paul Bourke 经典解法 --*/
    SegSegResult intr_circle_circle(const Point& c1, double r1, const Point& c2, double r2,
                                    double tol)
    {
      SegSegResult r;
      const double d = dist(c1, c2);
      if (d <= tol) {
        if (std::abs(r1 - r2) <= tol) {
          r.kind = SegSegKind::ArcOverlap;  // 重合（标记为弧重叠）
          return r;
        }
        return r;  // 同心不同径：无交
      }
      if (d > r1 + r2 + tol || d < std::abs(r1 - r2) - tol)
        return r;
      const double a  = (r1 * r1 - r2 * r2 + d * d) / (2.0 * d);
      const double h2 = r1 * r1 - a * a;
      if (h2 < 0.0) {
        if (h2 > -1e-9) {
          const double px = c1.x + a * (c2.x - c1.x) / d;
          const double py = c1.y + a * (c2.y - c1.y) / d;
          r.kind          = SegSegKind::OnePoint;
          r.p1            = {px, py};
          return r;
        }
        return r;
      }
      const double h  = std::sqrt(h2);
      const double px = c1.x + a * (c2.x - c1.x) / d;
      const double py = c1.y + a * (c2.y - c1.y) / d;
      const double rx = -(c2.y - c1.y) * (h / d);
      const double ry = (c2.x - c1.x) * (h / d);
      r.kind          = SegSegKind::TwoPoints;
      r.p1            = {px + rx, py + ry};
      r.p2            = {px - rx, py - ry};
      return r;
    }

    /*-- 段-段统一调度：根据 bulge 是否为 0 分派到三件套，
     *   并把圆交点过滤为"真在弧段上"。 --*/
    SegSegResult intr_seg_arc(const SegArc& a, const SegArc& b, double tol,
                              double same_point_tol = 1e-6)
    {
      SegSegResult r;
      const bool   aLine = std::abs(a.bulge) <= 1e-12;
      const bool   bLine = std::abs(b.bulge) <= 1e-12;

      if (aLine && bLine) {
        return intr_line_line(a.start, a.end, b.start, b.end, tol, same_point_tol);
      }

      /*-- 取 a/b 的圆心半径 --*/
      Point  ca{}, cb{};
      double ra = 0.0, rb = 0.0;
      bool   okA = true, okB = true;
      if (!aLine)
        okA = arc_radius_and_center(a.start, a.end, a.bulge, &ca, &ra);
      if (!bLine)
        okB = arc_radius_and_center(b.start, b.end, b.bulge, &cb, &rb);
      if (!okA || !okB) {
        /*-- 弧段数值退化（端点重合等）：回退到端点匹配 --*/
        SegSegResult fallback;
        if (same_point(a.start, b.start) || same_point(a.start, b.end) ||
            same_point(a.end, b.start) || same_point(a.end, b.end)) {
          fallback.kind = SegSegKind::OnePoint;
          fallback.p1   = same_point(a.start, b.start) ? a.start
                          : same_point(a.start, b.end) ? a.start
                                                       : a.end;
        }
        return fallback;
      }

      if (aLine && !bLine) {
        /*-- 直线 a 与圆弧 b --*/
        double              ts[2];
        const int           n = intr_line_circle(a.start, a.end, cb, rb, tol, ts);
        std::vector<Point>  pts;
        std::vector<double> tA, tB;
        for (int i = 0; i < n; ++i) {
          const Point p{a.start.x + ts[i] * (a.end.x - a.start.x),
                        a.start.y + ts[i] * (a.end.y - a.start.y)};
          if (angle_within_arc_sweep(cb, b.start, b.end, b.bulge, p, tol)) {
            pts.push_back(p);
            tA.push_back(ts[i]);
            tB.push_back(angle_of(cb, b.start) - angle_of(cb, p));  // 占位
          }
        }
        if (pts.empty())
          return r;
        if (pts.size() == 1) {
          r.kind = SegSegKind::OnePoint;
          r.p1   = pts[0];
          r.tA1  = tA[0];
          return r;
        }
        r.kind = SegSegKind::TwoPoints;
        r.p1   = pts[0];
        r.p2   = pts[1];
        r.tA1  = tA[0];
        r.tA2  = tA[1];
        return r;
      }

      if (!aLine && bLine) {
        /*-- 圆弧 a 与直线 b --*/
        double              ts[2];
        const int           n = intr_line_circle(b.start, b.end, ca, ra, tol, ts);
        std::vector<Point>  pts;
        std::vector<double> tA;
        for (int i = 0; i < n; ++i) {
          const Point p{b.start.x + ts[i] * (b.end.x - b.start.x),
                        b.start.y + ts[i] * (b.end.y - b.start.y)};
          if (angle_within_arc_sweep(ca, a.start, a.end, a.bulge, p, tol)) {
            pts.push_back(p);
            tA.push_back(angle_of(ca, a.start) - angle_of(ca, p));
          }
        }
        if (pts.empty())
          return r;
        if (pts.size() == 1) {
          r.kind = SegSegKind::OnePoint;
          r.p1   = pts[0];
          r.tA1  = tA[0];
          return r;
        }
        r.kind = SegSegKind::TwoPoints;
        r.p1   = pts[0];
        r.p2   = pts[1];
        r.tA1  = tA[0];
        r.tA2  = tA[1];
        return r;
      }

      /*-- 两弧：圆-圆求交后过滤 --*/
      SegSegResult cc = intr_circle_circle(ca, ra, cb, rb, tol);
      if (cc.kind == SegSegKind::ArcOverlap) {
        /*-- 同心同径：用"有向扫掠角区间求交"判定重叠，替代旧的端点落点启发式。
         *   思路：把每段弧的有向扫掠展开为以圆心为基准的 CCW 角区间 [s, s+len]，
         *         len∈(0,2π]；两区间求交（一份 + 2π 复制处理跨 0）得重叠角区间
         *         [α1,α2]，再映射回圆上点。 --*/
        auto norm2pi = [](double x) -> double {
          while (x < 0.0)
            x += 2.0 * kPi;
          while (x >= 2.0 * kPi)
            x -= 2.0 * kPi;
          return x;
        };
        const double aS   = angle_of(ca, a.start);
        const double aE   = angle_of(ca, a.end);
        const double bS   = angle_of(cb, b.start);
        const double bE   = angle_of(cb, b.end);
        const bool   aCcw = a.bulge >= 0.0;
        const bool   bCcw = b.bulge >= 0.0;
        /*-- CCW 区间 (start_angle∈[0,2π), length∈(0,2π])。
         *   CCW 弧：从 start 沿 CCW 到 end；CW 弧：反向，即 CCW 从 end 到 start。 --*/
        auto ccw_interval = [&](double s_ang, double e_ang, bool ccw) -> std::pair<double, double> {
          double s, d;
          if (ccw) {
            s = s_ang;
            d = e_ang - s_ang;
            while (d < 0.0)
              d += 2.0 * kPi;
          } else {
            s = e_ang;
            d = s_ang - e_ang;
            while (d < 0.0)
              d += 2.0 * kPi;
          }
          return {norm2pi(s), d};  // (起点角, 长度)
        };
        const auto   Ia      = ccw_interval(aS, aE, aCcw);
        const auto   Ib      = ccw_interval(bS, bE, bCcw);
        /*-- 把 a 展开成绝对角区间 [s_a, s_a+len_a]（可能跨 2π），
         *   b 复制一份偏移 +2π 以处理跨 0 重叠，取最长交集。 --*/
        const double aLo     = Ia.first;
        const double aHi     = Ia.first + Ia.second;
        double       bestLen = 0.0, bestLo = 0.0, bestHi = 0.0;
        for (int rep = 0; rep < 2; ++rep) {
          const double shift = rep * 2.0 * kPi;
          const double bLo   = Ib.first + shift;
          const double bHi   = Ib.first + Ib.second + shift;
          const double lo    = std::max(aLo, bLo);
          const double hi    = std::min(aHi, bHi);
          if (hi - lo > bestLen) {
            bestLen = hi - lo;
            bestLo  = lo;
            bestHi  = hi;
          }
        }
        if (bestLen <= tol) {
          return r;  // 同心同径但无重叠扫掠区
        }
        auto angle_to_pt = [&](double ang) -> Point {
          return {ca.x + ra * std::cos(ang), ca.y + ra * std::sin(ang)};
        };
        r.kind = SegSegKind::ArcOverlap;
        r.p1   = angle_to_pt(bestLo);
        r.p2   = angle_to_pt(bestHi);
        return r;
      }
      if (cc.kind == SegSegKind::None)
        return r;
      std::vector<Point> pts;
      auto               push_if_in_both = [&](const Point& p) {
        if (angle_within_arc_sweep(ca, a.start, a.end, a.bulge, p, tol) &&
            angle_within_arc_sweep(cb, b.start, b.end, b.bulge, p, tol)) {
          pts.push_back(p);
        }
      };
      push_if_in_both(cc.p1);
      if (cc.kind == SegSegKind::TwoPoints)
        push_if_in_both(cc.p2);
      if (pts.empty())
        return r;
      if (pts.size() == 1) {
        r.kind = SegSegKind::OnePoint;
        r.p1   = pts[0];
        return r;
      }
      r.kind = SegSegKind::TwoPoints;
      r.p1   = pts[0];
      r.p2   = pts[1];
      return r;
    }

    /*-- ============================================================
     *   切点参数化 + split_at_point
     * ============================================================ */

    /*-- 计算点 p 在段上的"沿段参数"：
     *   直线：投影 t∈[0,1]；
     *   弧：从 start 到 p 的有向扫掠角 / 总扫掠角。 --*/
    double seg_param(const SegArc& s, const Point& p, double tol)
    {
      if (std::abs(s.bulge) <= 1e-12) {
        const Point  d  = sub(s.end, s.start);
        const double L2 = dot(d, d);
        if (L2 <= 1e-18)
          return 0.0;
        double t = dot(sub(p, s.start), d) / L2;
        if (t < 0.0)
          t = 0.0;
        if (t > 1.0)
          t = 1.0;
        (void)tol;
        return t;
      }
      Point  c;
      double r = 0.0;
      if (!arc_radius_and_center(s.start, s.end, s.bulge, &c, &r))
        return 0.0;
      const double a_start = angle_of(c, s.start);
      const double a_end   = angle_of(c, s.end);
      const double a_p     = angle_of(c, p);
      const bool   ccw     = s.bulge >= 0.0;
      auto         delta   = [&](double from, double to) {
        double d = to - from;
        if (ccw) {
          while (d < 0.0)
            d += 2.0 * kPi;
        } else {
          while (d > 0.0)
            d -= 2.0 * kPi;
        }
        return d;
      };
      const double sweep = delta(a_start, a_end);
      if (std::abs(sweep) <= 1e-15)
        return 0.0;
      double sp = delta(a_start, a_p) / sweep;
      if (sp < 0.0)
        sp = 0.0;
      if (sp > 1.0)
        sp = 1.0;
      return sp;
    }

    /*-- 把段在点 p 处劈开为两段。
     *   直线：{start,p} 与 {p,end}。
     *   弧：以 delta_angle 比例计算子 bulge = tan(θi/4)。 --*/
    bool split_at_point(const SegArc& s, const Point& p, double tol, SegArc* out_first,
                        SegArc* out_second)
    {
      if (dist(p, s.start) <= tol) {
        if (out_second)
          *out_second = s;
        return true;
      }
      if (dist(p, s.end) <= tol) {
        if (out_first)
          *out_first = s;
        return true;
      }
      if (std::abs(s.bulge) <= 1e-12) {
        if (out_first)
          *out_first = SegArc{s.start, p, 0.0};
        if (out_second)
          *out_second = SegArc{p, s.end, 0.0};
        return true;
      }
      Point  c;
      double r = 0.0;
      if (!arc_radius_and_center(s.start, s.end, s.bulge, &c, &r))
        return false;
      const double a_start = angle_of(c, s.start);
      const double a_p     = angle_of(c, p);
      const double a_end   = angle_of(c, s.end);
      const bool   ccw     = s.bulge >= 0.0;
      auto         delta   = [&](double from, double to) {
        double d = to - from;
        if (ccw) {
          while (d < 0.0)
            d += 2.0 * kPi;
        } else {
          while (d > 0.0)
            d -= 2.0 * kPi;
        }
        return d;
      };
      const double theta1 = delta(a_start, a_p);
      const double theta2 = delta(a_p, a_end);
      /*-- 子 bulge：tan(θi/4)，符号继承总 bulge 方向 --*/
      const double sub1   = std::tan(theta1 / 4.0) * (ccw ? 1.0 : -1.0);
      const double sub2   = std::tan(theta2 / 4.0) * (ccw ? 1.0 : -1.0);
      if (out_first)
        *out_first = SegArc{s.start, p, sub1};
      if (out_second)
        *out_second = SegArc{p, s.end, sub2};
      return true;
    }

    /*-- 段起点切向量（用于反向重叠抵消的方向判定） --*/
    Point seg_tangent_start(const SegArc& s)
    {
      if (std::abs(s.bulge) <= 1e-12) {
        return normalize(sub(s.end, s.start));
      }
      Point  c;
      double r = 0.0;
      if (!arc_radius_and_center(s.start, s.end, s.bulge, &c, &r) || r <= 1e-15) {
        return normalize(sub(s.end, s.start));
      }
      /*-- bulge>0 CCW：起点切向 = 起点径向量旋转 +90° --*/
      const Point radial = normalize(sub(s.start, c));
      const int   sign   = (s.bulge >= 0.0) ? 1 : -1;
      return {-sign * radial.y, sign * radial.x};
    }

    /*-- ============================================================
     *   前向映射：primitive → TaggedSeg[]
     * ============================================================ */

    double json_num(const common::Json& v, double fb = 0.0)
    {
      return common::semantic_contour::json_number(v, fb);
    }

    /*-- A primitive → 起止点 + bulge。
     *   primitive = ["A", cx, cy, r, startDeg, endDeg, ccw]（角度单位：度） --*/
    bool parse_arc_primitive(const common::Json& prim, Point* start, Point* end, double* bulge,
                             Point* center, double* radius)
    {
      if (!prim.is_array() || prim.size() < 7)
        return false;
      const Point  c{json_num(prim[1]), json_num(prim[2])};
      const double r    = std::abs(json_num(prim[3]));
      const double sDeg = json_num(prim[4]);
      const double eDeg = json_num(prim[5]);
      const bool   ccw  = prim.size() <= 6 || !prim[6].is_boolean() || prim[6].get<bool>();
      const double s    = sDeg * kPi / 180.0;
      const double e    = eDeg * kPi / 180.0;
      Point        sp{c.x + r * std::cos(s), c.y + r * std::sin(s)};
      Point        ep{c.x + r * std::cos(e), c.y + r * std::sin(e)};
      /*-- 计算有向 sweep 角，再由 tan(sweep/4)=bulge 反推 --*/
      double       sweep = e - s;
      if (ccw) {
        while (sweep <= 0.0)
          sweep += 2.0 * kPi;
      } else {
        while (sweep >= 0.0)
          sweep -= 2.0 * kPi;
      }
      /*-- sweep 与 4·atan(bulge) 同号且绝对值相等 → bulge = tan(sweep/4) --*/
      const double b = std::tan(sweep / 4.0);
      *start         = sp;
      *end           = ep;
      *bulge         = b;
      *center        = c;
      *radius        = r;
      return true;
    }

    struct EntityView {
      const ParsedContourPath* path = nullptr;
      std::vector<TaggedSeg>   segs;
      std::vector<int>         prim_passthrough;  // E/S primitive 下标：原样保留
    };

    EntityView forward_entity(const ParsedContourPath& path, int entityIdx, double tol)
    {
      EntityView ev;
      ev.path           = &path;
      const auto& prims = path.primitives;
      for (int pi = 0; pi < static_cast<int>(prims.size()); ++pi) {
        const auto& prim = prims[pi];
        if (!prim.is_array() || prim.empty() || !prim[0].is_string()) {
          continue;
        }
        const std::string tag = prim[0].get<std::string>();
        if (tag == "L") {
          if (prim.size() < 5)
            continue;
          Point s{json_num(prim[1]), json_num(prim[2])};
          Point e{json_num(prim[3]), json_num(prim[4])};
          if (dist(s, e) <= tol)
            continue;
          TaggedSeg ts;
          ts.seg        = {s, e, 0.0};
          ts.entity     = entityIdx;
          ts.segIdx     = static_cast<int>(ev.segs.size());
          ts.origin     = 'L';
          ts.originPrim = pi;
          ev.segs.push_back(ts);
        } else if (tag == "A") {
          Point  s{}, e{}, c{};
          double b = 0.0, r = 0.0;
          if (!parse_arc_primitive(prim, &s, &e, &b, &c, &r))
            continue;
          if (dist(s, e) <= tol)
            continue;
          TaggedSeg ts;
          ts.seg        = {s, e, b};
          ts.entity     = entityIdx;
          ts.segIdx     = static_cast<int>(ev.segs.size());
          ts.origin     = 'A';
          ts.originPrim = pi;
          ev.segs.push_back(ts);
        } else if (tag == "C") {
          if (prim.size() < 4)
            continue;
          Point  c{json_num(prim[1]), json_num(prim[2])};
          double r = std::abs(json_num(prim[3]));
          if (r <= tol)
            continue;
          /*-- C 反向映射 v1 一律降级为 A：前向拆为两段半圆（bulge=1）。
           *   起止角任选 θ0，第一段 θ0→θ0+π，第二段 θ0+π→θ0+2π。 --*/
          const double theta0 = 0.0;
          Point        s1{c.x + r * std::cos(theta0), c.y + r * std::sin(theta0)};
          Point        m{c.x + r * std::cos(theta0 + kPi), c.y + r * std::sin(theta0 + kPi)};
          Point     e2{c.x + r * std::cos(theta0 + 2 * kPi), c.y + r * std::sin(theta0 + 2 * kPi)};
          TaggedSeg t1;
          t1.seg        = {s1, m, 1.0};
          t1.entity     = entityIdx;
          t1.segIdx     = static_cast<int>(ev.segs.size());
          t1.origin     = 'C';
          t1.originPrim = pi;
          ev.segs.push_back(t1);
          TaggedSeg t2;
          t2.seg        = {m, e2, 1.0};
          t2.entity     = entityIdx;
          t2.segIdx     = static_cast<int>(ev.segs.size());
          t2.origin     = 'C';
          t2.originPrim = pi;
          ev.segs.push_back(t2);
        } else if (tag == "LW") {
          const bool  closed = json_num(prim.size() > 1 ? prim[1] : common::Json{}, 0.0) != 0.0;
          const auto& raw    = prim.size() > 2 ? prim[2] : common::Json{};
          if (!raw.is_array())
            continue;
          struct VB {
            Point  p;
            double b;
          };
          std::vector<VB> vs;
          for (std::size_t i = 0; i + 2 < raw.size(); i += 3) {
            vs.push_back({{json_num(raw[i]), json_num(raw[i + 1])}, json_num(raw[i + 2])});
          }
          if (vs.size() < 2)
            continue;
          const std::size_t segCount = closed ? vs.size() : vs.size() - 1;
          for (std::size_t i = 0; i < segCount; ++i) {
            const auto& cur = vs[i];
            const auto& nxt = vs[(i + 1) % vs.size()];
            if (dist(cur.p, nxt.p) <= tol)
              continue;
            TaggedSeg ts;
            ts.seg        = {cur.p, nxt.p, cur.b};
            ts.entity     = entityIdx;
            ts.segIdx     = static_cast<int>(ev.segs.size());
            ts.origin     = 'L';
            ts.originPrim = pi;
            /*-- 保留 LW 源标记便于反向重组 --*/
            ts.origin     = 'W';
            ev.segs.push_back(ts);
          }
        } else if (tag == "P") {
          const bool closed = json_num(prim.size() > 1 ? prim[1] : common::Json{}, 0.0) != 0.0;
          const auto pts    = common::semantic_contour::points_from_flat_pairs(
              prim.size() > 2 ? prim[2] : common::Json{});
          if (pts.size() < 2)
            continue;
          const std::size_t segCount = closed ? pts.size() : pts.size() - 1;
          for (std::size_t i = 0; i < segCount; ++i) {
            const auto& cur = pts[i];
            const auto& nxt = pts[(i + 1) % pts.size()];
            if (dist(cur, nxt) <= tol)
              continue;
            TaggedSeg ts;
            ts.seg        = {cur, nxt, 0.0};
            ts.entity     = entityIdx;
            ts.segIdx     = static_cast<int>(ev.segs.size());
            ts.origin     = 'P';
            ts.originPrim = pi;
            ev.segs.push_back(ts);
          }
        } else if (tag == "E" || tag == "S") {
          ev.prim_passthrough.push_back(pi);
        }
      }
      return ev;
    }

    /*-- ============================================================
     *   反向映射：存活 TaggedSeg[] → primitives + vertices
     * ============================================================ */

    common::Json seg_to_L(const SegArc& s)
    {
      common::Json j = common::Json::array();
      j.push_back("L");
      j.push_back(s.start.x);
      j.push_back(s.start.y);
      j.push_back(s.end.x);
      j.push_back(s.end.y);
      return j;
    }

    /*-- 把存活段按 (originPrim, segIdx) 排序，按 origin 类型反向组装 --*/
    common::Json reverse_primitive_LW(int originPrim, const std::vector<TaggedSeg*>& segs)
    {
      /*-- 把同 originPrim 的存活子段按 segIdx 顺序串成 LW。
       *   每条子段 = (start, bulge)。最后一段补 end。 --*/
      if (segs.empty())
        return common::Json{};
      common::Json raw = common::Json::array();
      raw.push_back(segs.front()->seg.start.x);
      raw.push_back(segs.front()->seg.start.y);
      raw.push_back(segs.front()->seg.bulge);
      for (std::size_t i = 1; i < segs.size(); ++i) {
        /*-- 当前段起点 = 上一段终点（理论上一致） --*/
        raw.push_back(segs[i]->seg.start.x);
        raw.push_back(segs[i]->seg.start.y);
        raw.push_back(segs[i]->seg.bulge);
      }
      /*-- 末尾补终点 --*/
      raw.push_back(segs.back()->seg.end.x);
      raw.push_back(segs.back()->seg.end.y);
      raw.push_back(0.0);
      common::Json j = common::Json::array();
      j.push_back("LW");
      j.push_back(0);  // closed = false（截断后通常开环）
      j.push_back(std::move(raw));
      (void)originPrim;
      return j;
    }

    common::Json reverse_primitive_P(const std::vector<TaggedSeg*>& segs)
    {
      common::Json raw = common::Json::array();
      if (segs.empty())
        return common::Json{};
      raw.push_back(segs.front()->seg.start.x);
      raw.push_back(segs.front()->seg.start.y);
      for (auto* ts : segs) {
        raw.push_back(ts->seg.end.x);
        raw.push_back(ts->seg.end.y);
      }
      common::Json j = common::Json::array();
      j.push_back("P");
      j.push_back(0);
      j.push_back(std::move(raw));
      return j;
    }

    /*-- 反向 A：用原圆心/半径 + 新计算 start/end 角（弧度→度） --*/
    common::Json reverse_primitive_A(const SegArc& s, const Point& origin_center,
                                     double origin_radius)
    {
      Point  c;
      double r = 0.0;
      if (!arc_radius_and_center(s.start, s.end, s.bulge, &c, &r)) {
        /*-- bulge 退化或端点重合：用原圆心半径 --*/
        c = origin_center;
        r = origin_radius;
      }
      /*-- 优先沿用源圆心/半径（避免数值漂移），但用本段实际角度 --*/
      c                   = origin_center;
      r                   = origin_radius;
      const double aStart = std::atan2(s.start.y - c.y, s.start.x - c.x);
      const double aEnd   = std::atan2(s.end.y - c.y, s.end.x - c.x);
      const bool   ccw    = s.bulge >= 0.0;
      common::Json j      = common::Json::array();
      j.push_back("A");
      j.push_back(c.x);
      j.push_back(c.y);
      j.push_back(r);
      j.push_back(aStart * 180.0 / kPi);
      j.push_back(aEnd * 180.0 / kPi);
      j.push_back(ccw);
      return j;
    }

    /*-- ============================================================
     *   截断组装 + 重叠处理
     * ============================================================ */

    struct CutInfo {
      double param;  // 沿段参数
      Point  point;  // 切点位置
    };

    /*-- 把所有切点应用到一条段的存活 TaggedSeg 上，按 param 排序逐一切。
     *   preferred_pts[k] 若有效则覆盖由 t 反算的切点（P0 端点焊接用原端点坐标）。 --*/
    std::vector<SegArc> split_segment_by_params(const SegArc&              seg,
                                                const std::vector<double>& params, double tol,
                                                const std::vector<Point>* preferred_pts = nullptr)
    {
      std::vector<double> ts;
      std::vector<Point>  pts_at_t;  // 与 ts 对齐；仅内部 t 可能带 preferred
      ts.push_back(0.0);
      pts_at_t.push_back(seg.start);
      for (std::size_t i = 0; i < params.size(); ++i) {
        const double t = params[i];
        if (t > tol && t < 1.0 - tol) {
          ts.push_back(t);
          if (preferred_pts && i < preferred_pts->size())
            pts_at_t.push_back((*preferred_pts)[i]);
          else
            pts_at_t.push_back({std::numeric_limits<double>::quiet_NaN(), 0.0});
        }
      }
      ts.push_back(1.0);
      pts_at_t.push_back(seg.end);
      /*-- 按 t 排序并合并近重复（保留非 NaN preferred） --*/
      std::vector<std::size_t> order(ts.size());
      for (std::size_t i = 0; i < order.size(); ++i)
        order[i] = i;
      std::sort(order.begin(), order.end(),
                [&](std::size_t a, std::size_t b) { return ts[a] < ts[b]; });
      std::vector<double> ts2;
      std::vector<Point>  pt2;
      for (std::size_t oi : order) {
        if (!ts2.empty() && std::abs(ts[oi] - ts2.back()) < tol) {
          if (!std::isnan(pts_at_t[oi].x) && std::isnan(pt2.back().x))
            pt2.back() = pts_at_t[oi];
          continue;
        }
        ts2.push_back(ts[oi]);
        pt2.push_back(pts_at_t[oi]);
      }
      ts.swap(ts2);
      pts_at_t.swap(pt2);
      std::vector<SegArc> out;
      if (ts.size() < 2) {
        out.push_back(seg);
        return out;
      }
      /*-- 用 seg_param 反算切点（直线/弧通用）；有 preferred 则用之 --*/
      Point prev = seg.start;
      for (std::size_t i = 1; i < ts.size(); ++i) {
        const double t1 = ts[i];
        /*-- 该 t 对应的点 --*/
        Point        cur;
        if (!std::isnan(pts_at_t[i].x)) {
          cur = pts_at_t[i];
        } else if (std::abs(seg.bulge) <= 1e-12) {
          cur = {seg.start.x + t1 * (seg.end.x - seg.start.x),
                 seg.start.y + t1 * (seg.end.y - seg.start.y)};
        } else {
          Point  c;
          double r = 0.0;
          if (!arc_radius_and_center(seg.start, seg.end, seg.bulge, &c, &r)) {
            cur = seg.end;
          } else {
            const double aStart = angle_of(c, seg.start);
            const double aEnd   = angle_of(c, seg.end);
            const bool   ccw    = seg.bulge >= 0.0;
            double       sweep  = aEnd - aStart;
            if (ccw) {
              while (sweep <= 0.0)
                sweep += 2.0 * kPi;
            } else {
              while (sweep >= 0.0)
                sweep -= 2.0 * kPi;
            }
            const double a = aStart + sweep * t1;
            cur            = {c.x + r * std::cos(a), c.y + r * std::sin(a)};
          }
        }
        if (dist(prev, cur) <= tol) {
          prev = cur;
          continue;
        }
        /*-- 子段 (prev, cur)：从原始 seg 推 bulge --*/
        SegArc sub;
        sub.start = prev;
        sub.end   = cur;
        sub.bulge = 0.0;
        if (std::abs(seg.bulge) > 1e-12) {
          Point  c;
          double r = 0.0;
          if (arc_radius_and_center(seg.start, seg.end, seg.bulge, &c, &r)) {
            const double a_prev = angle_of(c, prev);
            const double a_cur  = angle_of(c, cur);
            const bool   ccw    = seg.bulge >= 0.0;
            double       theta  = a_cur - a_prev;
            if (ccw) {
              while (theta <= 0.0)
                theta += 2.0 * kPi;
            } else {
              while (theta >= 0.0)
                theta -= 2.0 * kPi;
            }
            sub.bulge = std::tan(theta / 4.0) * (ccw ? 1.0 : -1.0);
          }
        }
        out.push_back(sub);
        prev = cur;
      }
      return out;
    }

    /*-- 把 TaggedSeg 用切点集合切分；返回新生成子段（保持原 TaggedSeg 的元数据） --*/
    void apply_cuts_to_entity(EntityView& ev, const std::vector<std::vector<CutInfo>>& cutsPerSeg,
                              double tol)
    {
      /*-- cutsPerSeg[segSlot] = 该段上的所有切点 --*/
      /*-- 由于切分会增加段数，先在旧 seg 上收集切点参数，然后整体替换。 --*/
      std::vector<TaggedSeg> newSegs;
      newSegs.reserve(ev.segs.size());
      for (std::size_t i = 0; i < ev.segs.size(); ++i) {
        TaggedSeg& ts = ev.segs[i];
        if (ts.dead)
          continue;
        std::vector<double> params;
        std::vector<Point>  preferred;
        params.reserve(cutsPerSeg[i].size());
        preferred.reserve(cutsPerSeg[i].size());
        for (const auto& ci : cutsPerSeg[i]) {
          params.push_back(ci.param);
          preferred.push_back(ci.point);
        }
        auto subs = split_segment_by_params(ts.seg, params, tol, &preferred);
        if (subs.empty()) {
          /*-- 标记为 dead（极端数值情况） --*/
          continue;
        }
        /*-- split_segment_by_params 内部已把 0/1 与切点合并排序成 ts 数组，
         *   这里重算 ts 序列以与子段对齐（与 split 内部一致，保证下标匹配）。 --*/
        std::vector<double> spanTs;
        spanTs.push_back(0.0);
        for (double t : params) {
          if (t > tol && t < 1.0 - tol)
            spanTs.push_back(t);
        }
        spanTs.push_back(1.0);
        std::sort(spanTs.begin(), spanTs.end());
        spanTs.erase(std::unique(spanTs.begin(), spanTs.end(),
                                 [tol](double a, double b) { return std::abs(a - b) < tol; }),
                     spanTs.end());

        const int baseIdx = static_cast<int>(newSegs.size());
        for (std::size_t k = 0; k < subs.size(); ++k) {
          TaggedSeg ns;
          ns.seg        = subs[k];
          ns.entity     = ts.entity;
          ns.segIdx     = baseIdx + static_cast<int>(k);
          ns.origin     = ts.origin;
          ns.originPrim = ts.originPrim;
          /*-- 子段在原 seg param 域上的覆盖区间 [t_lo, t_hi] --*/
          double t_lo = 0.0, t_hi = 1.0;
          if (spanTs.size() == subs.size() + 1 && k + 1 < spanTs.size()) {
            t_lo = spanTs[k];
            t_hi = spanTs[k + 1];
          } else if (!spanTs.empty()) {
            /*-- 下标未对齐时的保守取值（理论不触发） --*/
            t_lo = spanTs.front();
            t_hi = spanTs.back();
          }
          /*-- 若子段中心 param 落入任一 deadSpan 内部 → ns.dead=true。
           *   用中心点而非"区间相交"：避免与 deadSpan 仅端点相切的邻居子段被误杀
           *   （例：drop 段 deadSpan=[0,0.5] 时，子段 [0.5,1.0] 中心 0.75 不在内 → 活）。 --*/
          const double t_mid = 0.5 * (t_lo + t_hi);
          const double pad   = 1e-9;
          for (const auto& sp : ts.deadSpans) {
            if (t_mid >= sp.first - pad && t_mid <= sp.second + pad) {
              ns.dead = true;
              break;
            }
          }
          newSegs.push_back(ns);
        }
      }
      ev.segs = std::move(newSegs);
    }

    /*-- 把相交/重叠产生的切点写入对应段的 cuts 容器 --*/
    void record_cut(std::vector<CutInfo>& cuts, const Point& p, double param)
    {
      CutInfo ci;
      ci.param = param;
      ci.point = p;
      cuts.push_back(ci);
    }

    /*-- ============================================================
     *   主流程：求交 + 重叠处理 + 截断 + 反向
     * ============================================================ */

    struct GlobalState {
      std::vector<EntityView> entities;
      double                  same_point_tol;
      double                  overlap_tol;
      double                  zero_length_tol;
      double                  endpoint_snap_tol;
      double                  tangent_tolerance;
      bool                    handle_self_intersect;
      bool                    cancel_opposite_overlap;
    };

    /*-- 把所有 TaggedSeg（跨 entity）展平，便于分桶配对 --*/
    struct FlatSeg {
      int  entity;
      int  segSlot;  // 在 entity.segs 中的下标
      BBox bbox;
    };

    /*-- P0：端点投影注入（不依赖网格分桶）。
     *   若段 S 的端点 P 落在另一段 T 内部（t∈(ε,1-ε) 且垂距 < endpoint_snap_tol），
     *   仅在 T 上记录切点，切点坐标优先用原始端点 P（便于半边焊接）。
     *   当前仅处理直线段 T（bulge≈0）；弧段可后续扩展。 --*/
    void inject_endpoint_projection_cuts(GlobalState&                                   gs,
                                         const std::vector<FlatSeg>&                    flat,
                                         std::vector<std::vector<std::vector<CutInfo>>>& allCuts,
                                         EntityIntersectStats&                          stats)
    {
      const double eps = 1e-9;
      for (std::size_t si = 0; si < flat.size(); ++si) {
        const auto& fsS = flat[si];
        const auto& S   = gs.entities[fsS.entity].segs[fsS.segSlot];
        if (S.dead)
          continue;
        const Point ends[2] = {S.seg.start, S.seg.end};
        for (const Point& P : ends) {
          for (std::size_t ti = 0; ti < flat.size(); ++ti) {
            if (ti == si)
              continue;
            const auto& fsT = flat[ti];
            auto&       T   = gs.entities[fsT.entity].segs[fsT.segSlot];
            if (T.dead)
              continue;
            /*-- 直线段：投影参数 + 垂距 --*/
            if (std::abs(T.seg.bulge) > 1e-12)
              continue;
            const Point  d  = sub(T.seg.end, T.seg.start);
            const double L2 = dot(d, d);
            if (L2 <= 1e-18)
              continue;
            const double t = dot(sub(P, T.seg.start), d) / L2;
            if (t <= eps || t >= 1.0 - eps)
              continue;  // 端点相邻不切（开区间）
            const Point  proj   = {T.seg.start.x + t * d.x, T.seg.start.y + t * d.y};
            const double perp_d = dist(P, proj);
            if (perp_d >= gs.endpoint_snap_tol)
              continue;
            /*-- 仅切 T；切点用原始端点坐标焊接 --*/
            record_cut(allCuts[fsT.entity][fsT.segSlot], P, t);
            ++stats.intersects;
          }
        }
      }
    }

    /*-- 均匀网格分桶（按段 AABB min/max 角点取整分桶，cell size 自适应）。
     *   每段插入它覆盖的所有桶（AABB min→max 范围内每个整数桶），保证段 AABB
     *   相交的段对必然在某桶中相遇。 --*/
    std::vector<std::pair<int, int>> candidate_pairs(const std::vector<FlatSeg>&     flat,
                                                     const std::vector<std::size_t>& entitySegBase,
                                                     double                          tol)
    {
      /*-- 自适应 cell size：取所有段长度的中位数，下限 1e-6（不强制 ≥1）。
       *   原下限 1.0 在小尺度几何下会一格装下所有段，导致退化但仍能产生 pair。
       *   保留 1.0 下限即可 —— 关键是让相交段的 AABB 进入至少一个共同桶。 --*/
      std::vector<double> lengths;
      lengths.reserve(flat.size());
      for (std::size_t i = 0; i < flat.size(); ++i) {
        const auto& e  = flat[i];
        double      dx = e.bbox.maxx - e.bbox.minx;
        double      dy = e.bbox.maxy - e.bbox.miny;
        lengths.push_back(std::hypot(dx, dy));
      }
      double cell = 1.0;
      if (!lengths.empty()) {
        std::vector<double> sorted = lengths;
        std::sort(sorted.begin(), sorted.end());
        cell = sorted[sorted.size() / 2];
        if (cell < 1.0)
          cell = 1.0;
      }
      /*-- 把每个段按 AABB 覆盖的桶分发。
       *   cell size 自适应：取所有段长度的中位数；下限 1.0 防过细；
       *   上限设为最长段长度，确保大段也至少被一个桶覆盖。 --*/
      std::unordered_map<long long, std::vector<int>> buckets;
      auto key = [](long long cx, long long cy) -> long long {
        /*-- 用 Cantor-like 配对，避免负数符号位干扰 --*/
        return (cx * 73856093LL) ^ (cy * 19349663LL);
      };
      for (int idx = 0; idx < static_cast<int>(flat.size()); ++idx) {
        const auto& bb = flat[idx].bbox;
        long long   x0 = static_cast<long long>(std::floor((bb.minx - tol) / cell));
        long long   y0 = static_cast<long long>(std::floor((bb.miny - tol) / cell));
        long long   x1 = static_cast<long long>(std::floor((bb.maxx + tol) / cell));
        long long   y1 = static_cast<long long>(std::floor((bb.maxy + tol) / cell));
        for (long long cx = x0; cx <= x1; ++cx)
          for (long long cy = y0; cy <= y1; ++cy)
            buckets[key(cx, cy)].push_back(idx);
      }
      /*-- 同桶配对 + 跨桶去重：用 set 记录已生成的 pair。
       *   每段插入它 AABB 覆盖的所有桶，AABB 相交的两段必然共享至少一个桶。
       *   注意：迭代 buckets 时若同时向 buckets 插入（reserve 触发 rehash）会 UB，
       *   故先收集所有桶的 (key, vec) 副本。 --*/
      std::vector<std::pair<long long, std::vector<int>>> bucketList;
      bucketList.reserve(buckets.size());
      for (auto& kv : buckets)
        bucketList.emplace_back(kv.first, kv.second);
      std::set<std::pair<int, int>>    seen;
      std::vector<std::pair<int, int>> pairs;
      for (auto& kv : bucketList) {
        const auto& vec = kv.second;
        for (std::size_t i = 0; i < vec.size(); ++i) {
          for (std::size_t j = i + 1; j < vec.size(); ++j) {
            int a = vec[i], b = vec[j];
            if (a > b)
              std::swap(a, b);
            auto key_pair = std::make_pair(a, b);
            if (seen.count(key_pair))
              continue;
            seen.insert(key_pair);
            if (!bbox_overlap(flat[a].bbox, flat[b].bbox, tol))
              continue;
            pairs.push_back(key_pair);
          }
        }
      }
      (void)entitySegBase;
      return pairs;
    }

    /*-- P1：同 primitive 相邻段「完全反向共线自重叠」—— 走出又原路返回。
     *   仅 full reverse（起止互换），不碰部分反向重叠 / XOR 挖洞。
     *   由 cancel_opposite_overlap 门控（默认 true）。 --*/
    bool try_full_reverse_adjacent_cancel(TaggedSeg& A, TaggedSeg& B, const GlobalState& gs,
                                          EntityIntersectStats& stats)
    {
      if (!gs.cancel_opposite_overlap)
        return false;
      if (std::abs(A.seg.bulge) > 1e-12 || std::abs(B.seg.bulge) > 1e-12)
        return false;
      /*-- 完全反向：A.start≈B.end 且 A.end≈B.start（链式相邻自然满足一端共享） --*/
      if (!(same_point(A.seg.start, B.seg.end) && same_point(A.seg.end, B.seg.start)))
        return false;
      const double lenA = dist(A.seg.start, A.seg.end);
      const double lenB = dist(B.seg.start, B.seg.end);
      if (lenA <= gs.zero_length_tol || lenB <= gs.zero_length_tol)
        return false;
      /*-- 保长删短；等长删后者（较大 segIdx） --*/
      if (lenA + gs.overlap_tol < lenB) {
        A.dead = true;
      } else if (lenB + gs.overlap_tol < lenA) {
        B.dead = true;
      } else if (A.segIdx >= B.segIdx) {
        A.dead = true;
      } else {
        B.dead = true;
      }
      ++stats.overlaps_removed;
      return true;
    }

    /*-- 处理一对 TaggedSeg 的相交/重叠：
     *   - OnePoint/TwoPoints → 在双方段上记录切点
     *   - SegmentOverlap/ArcOverlap → 标记 dead + 切点（处理三种重叠策略）
     *   返回是否产生了实际切点/删除（用于统计） --*/
    bool process_pair(GlobalState& gs, std::vector<std::vector<std::vector<CutInfo>>>& allCuts,
                      const std::vector<FlatSeg>& flat, int aFlat, int bFlat,
                      EntityIntersectStats& stats)
    {
      const auto& fa = flat[aFlat];
      const auto& fb = flat[bFlat];
      auto&       ea = gs.entities[fa.entity];
      auto&       eb = gs.entities[fb.entity];
      TaggedSeg&  A  = ea.segs[fa.segSlot];
      TaggedSeg&  B  = eb.segs[fb.segSlot];
      if (A.dead || B.dead)
        return false;

      /*-- 实体内自交：跳过相邻段（idx 差≤1，含闭合首尾）。
       *   "相邻"仅指同一 primitive 内的链式段（LW/P 的子段共享端点）；
       *   不同 primitive（如两条独立的 L）即使 segIdx 相差 1 也需参与求交。
       *   窄门：相邻且完全反向共线 → P1 删一段，不走求交。 --*/
      if (fa.entity == fb.entity && gs.handle_self_intersect) {
        if (A.originPrim == B.originPrim) {
          int diff = std::abs(A.segIdx - B.segIdx);
          if (diff <= 1) {
            if (diff == 1 && try_full_reverse_adjacent_cancel(A, B, gs, stats))
              return true;
            return false;
          }
          /*-- 同 primitive 闭合首尾相邻：max idx - 0 也算相邻 --*/
          /*-- （需统计该 primitive 内最大 segIdx；v1 简化：若 origin 为 W/P
           * 且首尾差极大则视为闭合相邻） --*/
          if ((A.origin == 'W' || A.origin == 'P') &&
              ((A.segIdx == 0 && B.segIdx >= 1) || (B.segIdx == 0 && A.segIdx >= 1))) {
            /*-- 进一步检查该 primitive 是否闭合：扫一遍 gs.entities --*/
            int maxIdxInPrim = -1, minIdxInPrim = INT_MAX;
            for (const auto& s : ea.segs) {
              if (s.originPrim == A.originPrim) {
                maxIdxInPrim = std::max(maxIdxInPrim, s.segIdx);
                minIdxInPrim = std::min(minIdxInPrim, s.segIdx);
              }
            }
            (void)minIdxInPrim;
            /*-- 只有当另一段是最大 idx 时才视为首尾相邻 --*/
            if ((A.segIdx == 0 && B.segIdx == maxIdxInPrim) ||
                (B.segIdx == 0 && A.segIdx == maxIdxInPrim)) {
              if (try_full_reverse_adjacent_cancel(A, B, gs, stats))
                return true;
              return false;
            }
          }
        }
      } else if (fa.entity == fb.entity && !gs.handle_self_intersect) {
        return false;
      }

      SegSegResult r = intr_seg_arc(A.seg, B.seg, gs.overlap_tol, gs.same_point_tol);
      if (r.kind == SegSegKind::None)
        return false;

      /*-- 内部相切不产生切分：弧顶贴边不是穿越，不应拆成两个弧段。 --*/
      if (r.kind == SegSegKind::OnePoint && (std::abs(A.seg.bulge) <= 1e-12) !=
                                               (std::abs(B.seg.bulge) <= 1e-12)) {
        const SegArc& line = std::abs(A.seg.bulge) <= 1e-12 ? A.seg : B.seg;
        const SegArc& arc  = std::abs(A.seg.bulge) <= 1e-12 ? B.seg : A.seg;
        Point center;
        double radius = 0.0;
        const Point line_delta = sub(line.end, line.start);
        const double line_length = length(line_delta);
        if (line_length > 1e-12 && arc_radius_and_center(arc.start, arc.end, arc.bulge,
                                                          &center, &radius)) {
          const double center_to_line = std::abs(perp_dot(line_delta, sub(center, line.start))) /
                                        line_length;
          if (std::abs(center_to_line - radius) <= gs.tangent_tolerance) return false;
        }
      }

      /*-- 切点收集 --*/
      auto snap_to_endpoint = [&gs](const SegArc& seg, const Point& point) {
        if (dist(point, seg.start) <= gs.endpoint_snap_tol) return seg.start;
        if (dist(point, seg.end) <= gs.endpoint_snap_tol) return seg.end;
        return point;
      };
      auto record_normalized_cut = [&](const Point& point) {
        Point normalized = snap_to_endpoint(A.seg, point);
        normalized = snap_to_endpoint(B.seg, normalized);
        record_cut(allCuts[fa.entity][fa.segSlot], normalized,
                   seg_param(A.seg, normalized, gs.same_point_tol));
        record_cut(allCuts[fb.entity][fb.segSlot], normalized,
                   seg_param(B.seg, normalized, gs.same_point_tol));
      };

      if (r.kind == SegSegKind::OnePoint || r.kind == SegSegKind::TwoPoints) {
        ++stats.intersects;
        record_normalized_cut(r.p1);
        if (r.kind == SegSegKind::TwoPoints) record_normalized_cut(r.p2);
        return true;
      }

      /*-- 重叠处理 --*/
      ++stats.overlaps_removed;
      const bool   sameEntity = (fa.entity == fb.entity);
      /*-- 1. 完全重叠：删除其中较短/后者 --*/
      const double lenA       = dist(A.seg.start, A.seg.end);
      const double lenB       = dist(B.seg.start, B.seg.end);
      /*-- 估算重叠区段长度 --*/
      const double ovLen      = dist(r.p1, r.p2);
      const bool   fullA      = (ovLen >= lenA - gs.overlap_tol);
      const bool   fullB      = (ovLen >= lenB - gs.overlap_tol);
      if (fullA && fullB) {
        /*-- 完全重叠：删除 B（保留 A） --*/
        B.dead = true;
        return true;
      }
      /*-- 2. 部分重叠：所有重叠(含反向部分重叠)统一走下方并集逻辑 —— 保长删短、
       *   尾巴并入,不在主线挖洞。原反向抵消(异或)会挖空长线破坏外轮廓,已移除。 --*/

      /*-- 同向部分重叠：两边都在 r.p1/r.p2 切（让 apply_cuts 把双方切成 首+公共+尾 三段）。
       *   只在 drop 段的公共子区间 [p1,p2] 上加 deadSpan → apply_cuts 切分后 drop 的公共子段死、
       *   首/尾活；keep 段全活 → 最终并集 = keep 全部 + drop 的非重叠首/尾。 --*/
      const double lenA2 = dist(A.seg.start, A.seg.end);
      const double lenB2 = dist(B.seg.start, B.seg.end);
      bool         keepA = (lenA2 >= lenB2 - gs.overlap_tol);
      TaggedSeg&   keep  = keepA ? A : B;
      TaggedSeg&   drop  = keepA ? B : A;
      /*-- 两边都在重叠端点处切（按各自 seg_param 域） --*/
      record_cut(allCuts[fa.entity][fa.segSlot], r.p1, seg_param(A.seg, r.p1, gs.same_point_tol));
      record_cut(allCuts[fb.entity][fb.segSlot], r.p1, seg_param(B.seg, r.p1, gs.same_point_tol));
      if (!fullA && !fullB) {
        record_cut(allCuts[fa.entity][fa.segSlot], r.p2, seg_param(A.seg, r.p2, gs.same_point_tol));
        record_cut(allCuts[fb.entity][fb.segSlot], r.p2, seg_param(B.seg, r.p2, gs.same_point_tol));
      }
      /*-- drop 段在公共子段区间 [param_p1, param_p2] 上加 deadSpan（仅 drop） --*/
      {
        const double dp1 = seg_param(drop.seg, r.p1, gs.same_point_tol);
        const double dp2 = seg_param(drop.seg, r.p2, gs.same_point_tol);
        double       lo = dp1, hi = dp2;
        if (lo > hi)
          std::swap(lo, hi);
        drop.deadSpans.push_back({lo, hi});
      }
      (void)keep;
      return true;
    }

    /*-- 反向组装一条 entity：存活 TaggedSeg → primitives + vertices --*/
    ParsedContourPath reverse_entity(const EntityView& ev, double tol)
    {
      ParsedContourPath out;
      out.polyline.layer = ev.path->polyline.layer;

      /*-- 收集所有存活段，按 (originPrim, segIdx) 排序保证稳定输出 --*/
      std::vector<const TaggedSeg*> alive;
      alive.reserve(ev.segs.size());
      for (const auto& ts : ev.segs) {
        if (!ts.dead && dist(ts.seg.start, ts.seg.end) > tol) {
          alive.push_back(&ts);
        }
      }
      std::sort(alive.begin(), alive.end(), [](const TaggedSeg* a, const TaggedSeg* b) {
        if (a->originPrim != b->originPrim)
          return a->originPrim < b->originPrim;
        return a->segIdx < b->segIdx;
      });

      /*-- 透传 E/S primitive 放最后输出（避免与 L/A/C 顺序混淆） --*/
      /*-- 先按 (originPrim, segIdx) 反向重组 L/A/C/P/LW --*/
      std::vector<const TaggedSeg*> ordered = alive;

      /*-- 按 originPrim 分组，决定反向方式 --*/
      std::size_t                   i       = 0;
      while (i < ordered.size()) {
        int                           prim   = ordered[i]->originPrim;
        char                          origin = ordered[i]->origin;
        std::vector<const TaggedSeg*> group;
        while (i < ordered.size() && ordered[i]->originPrim == prim) {
          group.push_back(ordered[i]);
          ++i;
        }
        if (group.empty())
          continue;

        if (origin == 'L' || origin == 'A' || origin == 'C') {
          /*-- 每条段独立成 primitive（A 用原圆心半径，C 降级为 A） --*/
          for (const auto* ts : group) {
            if (origin == 'L') {
              out.primitives.push_back(seg_to_L(ts->seg));
            } else {
              /*-- A / C 都输出 A，用源 primitive 的圆心半径 --*/
              Point       c{};
              double      r       = 0.0;
              const auto& srcPrim = ev.path->primitives[prim];
              if (origin == 'A' && srcPrim.is_array() && srcPrim.size() >= 4) {
                c = {json_num(srcPrim[1]), json_num(srcPrim[2])};
                r = std::abs(json_num(srcPrim[3]));
              } else if (origin == 'C' && srcPrim.is_array() && srcPrim.size() >= 4) {
                c = {json_num(srcPrim[1]), json_num(srcPrim[2])};
                r = std::abs(json_num(srcPrim[3]));
              }
              out.primitives.push_back(reverse_primitive_A(ts->seg, c, r));
            }
          }
        } else if (origin == 'W') {
          /*-- LW：按 segIdx 顺序串成一条 LW（断裂时拆多条） --*/
          std::vector<std::vector<TaggedSeg*>> runs;
          std::vector<TaggedSeg*>              current;
          int                                  lastSegIdx = -2;
          Point                                lastEnd{};
          bool                                 first = true;
          for (const auto* ts : group) {
            if (!first && (ts->segIdx != lastSegIdx + 1 || dist(ts->seg.start, lastEnd) > tol)) {
              runs.push_back(current);
              current.clear();
            }
            TaggedSeg* mut = const_cast<TaggedSeg*>(ts);
            current.push_back(mut);
            lastSegIdx = ts->segIdx;
            lastEnd    = ts->seg.end;
            first      = false;
          }
          if (!current.empty())
            runs.push_back(current);
          for (auto& run : runs) {
            if (run.empty())
              continue;
            std::vector<TaggedSeg*> ptrs = run;
            out.primitives.push_back(reverse_primitive_LW(prim, ptrs));
          }
        } else if (origin == 'P') {
          std::vector<TaggedSeg*> ptrs;
          for (auto* ts : group)
            ptrs.push_back(const_cast<TaggedSeg*>(ts));
          out.primitives.push_back(reverse_primitive_P(ptrs));
        }
      }

      /*-- 透传 E/S primitive（追加到末尾；E/S 不参与求交/截断，原样保留） --*/
      for (int pi : ev.prim_passthrough) {
        out.primitives.push_back(ev.path->primitives[pi]);
      }

      /*-- 重新离散化 polyline.vertices，保证与 primitives 一致 --*/
      std::string err;
      for (const auto& prim : out.primitives) {
        auto pts = primitive_to_points(prim, &err);
        for (const auto& p : pts) {
          if (out.polyline.vertices.empty() || !same_point(out.polyline.vertices.back(), p)) {
            out.polyline.vertices.push_back(p);
          }
        }
      }
      return out;
    }

  }  // namespace

  std::vector<ParsedContourPath>
  intersect_truncate_paths(const std::vector<ParsedContourPath>& paths,
                           const EntityIntersectConfig& config, EntityIntersectStats* stats)
  {

    EntityIntersectStats local;
    local.input_count = paths.size();

    GlobalState gs;
    gs.same_point_tol          = config.same_point_tol;
    gs.overlap_tol             = config.overlap_tol;
    gs.zero_length_tol         = config.zero_length_tol;
    gs.endpoint_snap_tol       = config.endpoint_snap_tol;
    gs.tangent_tolerance       = config.tangent_tolerance;
    gs.handle_self_intersect   = config.handle_self_intersect;
    gs.cancel_opposite_overlap = config.cancel_opposite_overlap;

    /*-- 阶段1：前向映射 --*/
    gs.entities.reserve(paths.size());
    for (std::size_t i = 0; i < paths.size(); ++i) {
      gs.entities.push_back(forward_entity(paths[i], static_cast<int>(i), gs.zero_length_tol));
    }

    /*-- 阶段2：展平 + 候选对 + 求交 + 重叠处理 --*/
    std::vector<FlatSeg> flat;
    for (int ei = 0; ei < static_cast<int>(gs.entities.size()); ++ei) {
      for (int si = 0; si < static_cast<int>(gs.entities[ei].segs.size()); ++si) {
        FlatSeg fs;
        fs.entity  = ei;
        fs.segSlot = si;
        fs.bbox    = seg_bbox(gs.entities[ei].segs[si].seg);
        flat.push_back(fs);
      }
    }

    /*-- allCuts[entity][segSlot] = 该段的切点列表 --*/
    std::vector<std::vector<std::vector<CutInfo>>> allCuts(gs.entities.size());
    for (std::size_t e = 0; e < gs.entities.size(); ++e) {
      allCuts[e].resize(gs.entities[e].segs.size());
    }

    auto pairs = candidate_pairs(flat, {}, gs.overlap_tol);
    /*-- 用"活的 flat 下标 → entity/segSlot"在线查询；flat 下标在 dead 后保持稳定 --*/
    for (const auto& pr : pairs) {
      process_pair(gs, allCuts, flat, pr.first, pr.second, local);
    }
    /*-- P0：网格配对可能漏掉 T 型端点相接；独立端点投影注入补全切点 --*/
    inject_endpoint_projection_cuts(gs, flat, allCuts, local);

    /*-- 阶段3：截断组装（每条 entity 各自应用切点） --*/
    for (std::size_t e = 0; e < gs.entities.size(); ++e) {
      apply_cuts_to_entity(gs.entities[e], allCuts[e], gs.same_point_tol);
    }

    /*-- 阶段4：反向映射 + 重离散化 --*/
    std::vector<ParsedContourPath> out;
    out.reserve(gs.entities.size());
    for (const auto& ev : gs.entities) {
      out.push_back(reverse_entity(ev, gs.zero_length_tol));
      local.segments_after += ev.segs.size();
    }
    local.output_count = out.size();

    if (stats)
      *stats = local;
    return out;
  }

}  // namespace contour
