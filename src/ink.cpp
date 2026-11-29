#include "ink.h"

#include <QJsonArray>
#include <QPainter>
#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace {
struct Node {
    QPointF pt;
    double r;
    bool joint;
};

double dist3(const Sample &s, const Sample &a, const Sample &b, float ra, float rb, float rs) {
    // Distance from s to segment ab in (x, y, r) space.
    const double ax = a.x, ay = a.y, ar = ra, bx = b.x, by = b.y, br = rb;
    const double dx = bx - ax, dy = by - ay, dr = br - ar;
    const double len2 = dx * dx + dy * dy + dr * dr;
    double t = len2 > 0 ? ((s.x - ax) * dx + (s.y - ay) * dy + (rs - ar) * dr) / len2 : 0;
    t = std::clamp(t, 0.0, 1.0);
    const double px = ax + t * dx - s.x, py = ay + t * dy - s.y, pr = ar + t * dr - rs;
    return std::sqrt(px * px + py * py + pr * pr);
}

// Iterative, so a 10 000-sample stroke can't blow the stack.
void rdp(const QVector<Sample> &s, const QVector<float> &r, double tol, QVector<bool> &keep) {
    QVector<std::pair<int, int>> stack{{0, int(s.size()) - 1}};
    while (!stack.isEmpty()) {
        const auto [a, b] = stack.takeLast();
        if (b <= a + 1)
            continue;
        double best = -1;
        int index = -1;
        for (int i = a + 1; i < b; ++i) {
            const double d = dist3(s[i], s[a], s[b], r[a], r[b], r[i]);
            if (d > best) { best = d; index = i; }
        }
        if (best > tol) {
            keep[index] = true;
            stack.append({a, index});
            stack.append({index, b});
        }
    }
}

constexpr double Kappa = 0.5522847498;

void addCircle(QPainterPath &path, QPointF c, double r) {
    // Positive shoelace orientation in y-down space; polygons below match it
    // so nonzero filling never punches holes where shapes overlap.
    const double k = Kappa * r;
    path.moveTo(c.x() + r, c.y());
    path.cubicTo(c.x() + r, c.y() + k, c.x() + k, c.y() + r, c.x(), c.y() + r);
    path.cubicTo(c.x() - k, c.y() + r, c.x() - r, c.y() + k, c.x() - r, c.y());
    path.cubicTo(c.x() - r, c.y() - k, c.x() - k, c.y() - r, c.x(), c.y() - r);
    path.cubicTo(c.x() + k, c.y() - r, c.x() + r, c.y() - k, c.x() + r, c.y());
    path.closeSubpath();
}

void addPolygon(QPainterPath &path, std::initializer_list<QPointF> pts) {
    const auto *p = pts.begin();
    const int n = int(pts.size());
    double area = 0;
    for (int i = 0; i < n; ++i) {
        const QPointF &a = p[i], &b = p[(i + 1) % n];
        area += a.x() * b.y() - b.x() * a.y();
    }
    if (std::abs(area) < 1e-9)
        return;
    path.moveTo(p[0]);
    if (area < 0)
        for (int i = n - 1; i >= 1; --i) path.lineTo(p[i]);
    else
        for (int i = 1; i < n; ++i) path.lineTo(p[i]);
    path.closeSubpath();
}

// The hull of two circles: the trapezoid between their outer tangents.
struct Body {
    bool valid = false;
    QPointF a1, b1, a2, b2;  // Start/end points on each tangent side.
};

Body addCapsuleBody(QPainterPath &path, const Node &n0, const Node &n1) {
    const QPointF d = n1.pt - n0.pt;
    const double len = std::hypot(d.x(), d.y());
    if (len <= std::abs(n0.r - n1.r) + 1e-6)
        return {}; // One circle contains the other.
    // The tangent normals are the direction rotated by ±alpha, where
    // cos(alpha) = (r0 - r1) / len; rotating by hand avoids four trig calls.
    const double ux = d.x() / len, uy = d.y() / len;
    const double c = std::clamp((n0.r - n1.r) / len, -1.0, 1.0), sn = std::sqrt(1 - c * c);
    const QPointF u1(ux * c - uy * sn, uy * c + ux * sn);
    const QPointF u2(ux * c + uy * sn, uy * c - ux * sn);
    Body body{true, n0.pt + u1 * n0.r, n1.pt + u1 * n1.r, n0.pt + u2 * n0.r, n1.pt + u2 * n1.r};
    addPolygon(path, {body.a1, body.b1, body.b2, body.a2});
    return body;
}

QPointF catmull(QPointF p0, QPointF p1, QPointF p2, QPointF p3, double t) {
    const double t2 = t * t, t3 = t2 * t;
    return 0.5 * ((2 * p1) + (-p0 + p2) * t + (2 * p0 - 5 * p1 + 4 * p2 - p3) * t2 + (-p0 + 3 * p1 - 3 * p2 + p3) * t3);
}

QByteArray num(double v) {
    QByteArray s = QByteArray::number(v, 'f', 2);
    if (s.contains('.')) {
        while (s.endsWith('0')) s.chop(1);
        if (s.endsWith('.')) s.chop(1);
    }
    return s == "-0" ? "0" : s;
}

// Points (page units) the densified spline may stray from the true curve:
// under half a device pixel at the deepest zoom on a 2x screen.
constexpr double Flatness = 0.03;

// The spline the outline follows, densified so curves read smooth at any
// zoom. Hit testing walks the same nodes, so the eraser touches exactly what
// is drawn even where fast strokes curve far from their raw samples.
QVector<Node> densify(const Stroke &stroke) {
    const int n = stroke.samples.size();
    QVector<Node> nodes;
    if (n == 0)
        return nodes;
    nodes.reserve(n * 3);
    for (int i = 0; i < n - 1; ++i) {
        const QPointF p0 = stroke.point(std::max(0, i - 1)), p1 = stroke.point(i), p2 = stroke.point(i + 1),
                      p3 = stroke.point(std::min(n - 1, i + 2));
        const double r1 = stroke.radius(i), r2 = stroke.radius(i + 1);
        // As many steps as the curve needs to stay within Flatness of the
        // spline, and never more than one per 1.5 pt. The segment is a cubic
        // Bézier (p1, b1, b2, p2), and n chords stray from it by about
        // 3/4 · |second difference| / n². Only the part across the chord
        // shows (speeding up along it doesn't), so a straight span is one step.
        const QPointF b1 = p1 + (p2 - p0) / 6, b2 = p2 - (p3 - p1) / 6;
        const QPointF d1 = p1 - 2 * b1 + b2, d2 = b1 - 2 * b2 + p2;
        const double len = QLineF(p1, p2).length();
        auto across = [&](QPointF d) {
            return len > 1e-9 ? std::abs(d.x() * (p2.y() - p1.y()) - d.y() * (p2.x() - p1.x())) / len
                              : std::hypot(d.x(), d.y());
        };
        const double bend = std::max(across(d1), across(d2));
        const int curved = int(std::ceil(std::sqrt(0.75 * bend / Flatness)));
        const int steps = std::clamp(std::min(curved, int(std::ceil(len / 1.5))), 1, 12);
        for (int s = 0; s < steps; ++s) {
            const double t = double(s) / steps;
            nodes.append({s == 0 ? p1 : catmull(p0, p1, p2, p3, t), r1 + (r2 - r1) * t, s == 0});
        }
    }
    nodes.append({stroke.point(n - 1), stroke.radius(n - 1), true});
    return nodes;
}

// Exactly what the outline covers: the spline overshoots its samples on
// sharp turns, so bounds come from the same nodes, never the raw samples.
QRectF splineBounds(const Stroke &stroke) {
    QRectF r;
    for (const auto &n : densify(stroke)) {
        const QRectF c(n.pt.x() - n.r, n.pt.y() - n.r, 2 * n.r, 2 * n.r);
        r = r.isNull() ? c : r.united(c);
    }
    return r.adjusted(-0.5, -0.5, 0.5, 0.5);
}

void paintOne(QPainter &painter, const Stroke &stroke) {
    painter.save();
    painter.setPen(Qt::NoPen);
    painter.setRenderHint(QPainter::Antialiasing);
    QColor c = stroke.color;
    if (stroke.tool == Tool::Highlighter) {
        c.setAlphaF(Ink::HighlightAlpha);
        painter.setCompositionMode(QPainter::CompositionMode_Multiply);
    }
    painter.setBrush(c);
    const auto path = stroke.path();
    // Qt builds a path's raster form lazily inside its shared data, so two
    // render threads drawing the same outline at once would race on it.
    std::lock_guard lock(stroke.drawMutex());
    painter.drawPath(*path);
    painter.restore();
}

double segmentDistance(QPointF a, QPointF b, QPointF c, QPointF d) {
    auto pointSeg = [](QPointF p, QPointF a, QPointF b) {
        const QPointF ab = b - a;
        const double len2 = QPointF::dotProduct(ab, ab);
        const double t = len2 > 0 ? std::clamp(QPointF::dotProduct(p - a, ab) / len2, 0.0, 1.0) : 0.0;
        const QPointF q = a + ab * t - p;
        return std::hypot(q.x(), q.y());
    };
    auto cross = [](QPointF o, QPointF a, QPointF b) {
        return (a.x() - o.x()) * (b.y() - o.y()) - (a.y() - o.y()) * (b.x() - o.x());
    };
    const double d1 = cross(c, d, a), d2 = cross(c, d, b), d3 = cross(a, b, c), d4 = cross(a, b, d);
    if (((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0)) && ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0)))
        return 0;
    return std::min({pointSeg(a, c, d), pointSeg(b, c, d), pointSeg(c, a, b), pointSeg(d, a, b)});
}
}

float Stroke::radius(int i) const { return Ink::radiusFor(tool, width, samples[i].p); }

std::shared_ptr<const QPainterPath> Stroke::path(bool cache) const {
    auto cached = m_path.load();
    if (!cached) {
        cached = std::make_shared<const QPainterPath>(Ink::outline(*this));
        if (cache)
            m_path.store(cached);
    }
    return cached;
}

void Stroke::releasePath() const { m_path.store(nullptr); }

QRectF Stroke::bounds() const {
    if (m_finalized)
        return m_bounds;
    return splineBounds(*this);
}

void Stroke::finalize() {
    m_finalized = false;
    m_bounds = bounds();
    m_finalized = true;
}

namespace Ink {

float radiusFor(Tool tool, float width, float pressure) {
    if (tool == Tool::Highlighter)
        return width / 2;
    // A gentle curve: light touches thin out, firm ones swell, and 0.5 is
    // the nominal width so mouse strokes match the preset exactly.
    const float p = std::clamp(pressure, 0.f, 1.f);
    return width / 2 * (0.3f + 1.4f * p);
}

QVector<Sample> simplify(const QVector<Sample> &samples, Tool tool, float width, double tolerance) {
    if (samples.size() <= 2)
        return samples;
    QVector<float> r(samples.size());
    for (int i = 0; i < samples.size(); ++i)
        r[i] = radiusFor(tool, width, samples[i].p);
    QVector<bool> keep(samples.size(), false);
    keep.first() = keep.last() = true;
    rdp(samples, r, tolerance, keep);
    QVector<Sample> out;
    for (int i = 0; i < samples.size(); ++i)
        if (keep[i])
            out.append(samples[i]);
    return out;
}

QPainterPath outline(const Stroke &stroke) {
    QPainterPath path;
    path.setFillRule(Qt::WindingFill);
    const int n = stroke.samples.size();
    if (n == 0)
        return path;
    if (n == 1) {
        addCircle(path, stroke.point(0), stroke.radius(0));
        return path;
    }

    const QVector<Node> nodes = densify(stroke);

    // Round joints only where the input turned; between spline steps the
    // tangent change is far below a hairline.
    // A joint needs its round cap only where the stroke turns noticeably or
    // ends; on gentle curves the capsules already meet within a hairline
    // (gap depth ≈ r·θ²/8), and skipping those circles keeps paths light.
    QVector<bool> circled(nodes.size(), false);
    for (int i = 0; i < nodes.size(); ++i) {
        if (!nodes[i].joint)
            continue;
        bool round = i == 0 || i == nodes.size() - 1;
        if (!round) {
            const QPointF a = nodes[i].pt - nodes[i - 1].pt, b = nodes[i + 1].pt - nodes[i].pt;
            const double la = std::hypot(a.x(), a.y()), lb = std::hypot(b.x(), b.y());
            round = la < 1e-6 || lb < 1e-6 ||
                    QPointF::dotProduct(a, b) / (la * lb) < std::cos(0.3) ||
                    std::abs(nodes[i - 1].r - nodes[i + 1].r) > 0.5 * nodes[i].r;
        }
        if (round) {
            addCircle(path, nodes[i].pt, nodes[i].r);
            circled[i] = true;
        }
    }
    // Consecutive bodies meet at an angle wherever the spline bends, leaving
    // a thin wedge on the outside of the curve; a triangle per side closes it.
    Body previous;
    for (int i = 0; i + 1 < nodes.size(); ++i) {
        const Body body = addCapsuleBody(path, nodes[i], nodes[i + 1]);
        if (!body.valid) {
            // One circle holds the other, so the span is just the larger
            // circle; a sharp pressure swell would vanish without it.
            const int big = nodes[i].r >= nodes[i + 1].r ? i : i + 1;
            if (!circled[big]) {
                addCircle(path, nodes[big].pt, nodes[big].r);
                circled[big] = true;
            }
        }
        if (previous.valid && body.valid) {
            addPolygon(path, {nodes[i].pt, previous.b1, body.a1});
            addPolygon(path, {nodes[i].pt, previous.b2, body.a2});
        }
        previous = body;
    }
    return path;
}

void paint(QPainter &painter, const QList<StrokePtr> &strokes) {
    for (const auto &s : strokes)
        if (s->tool == Tool::Highlighter)
            paintOne(painter, *s);
    for (const auto &s : strokes)
        if (s->tool != Tool::Highlighter)
            paintOne(painter, *s);
}

bool hits(const Stroke &stroke, QPointF a, QPointF b, double r) {
    const int n = stroke.samples.size();
    if (n == 0)
        return false;
    const QRectF sweep = QRectF(a, b).normalized().adjusted(-r, -r, r, r);
    if (!sweep.intersects(stroke.bounds()))
        return false;
    if (n == 1)
        return segmentDistance(a, b, stroke.point(0), stroke.point(0)) <= r + stroke.radius(0);
    const QVector<Node> nodes = densify(stroke);
    for (int i = 0; i + 1 < nodes.size(); ++i) {
        const double reach = r + std::max(nodes[i].r, nodes[i + 1].r);
        if (segmentDistance(a, b, nodes[i].pt, nodes[i + 1].pt) <= reach)
            return true;
    }
    return false;
}

QString encodeSamples(const QVector<Sample> &samples) {
    QByteArray out;
    out.reserve(samples.size() * 5);
    auto put = [&out](qint64 v) {
        quint64 z = quint64((v << 1) ^ (v >> 63)); // zigzag
        do {
            const quint8 byte = z & 0x7f;
            z >>= 7;
            out.append(char(byte | (z ? 0x80 : 0)));
        } while (z);
    };
    qint64 px = 0, py = 0, pp = 0;
    for (const auto &s : samples) {
        const qint64 x = std::llround(s.x * 100.0), y = std::llround(s.y * 100.0), p = std::llround(s.p * 1000.0);
        put(x - px); put(y - py); put(p - pp);
        px = x; py = y; pp = p;
    }
    return QString::fromLatin1(out.toBase64());
}

QVector<Sample> decodeSamples(const QString &data) {
    const QByteArray in = QByteArray::fromBase64(data.toLatin1());
    QVector<Sample> out;
    int i = 0;
    auto get = [&](bool &ok) -> qint64 {
        quint64 z = 0;
        for (int shift = 0; i < in.size() && shift < 64; shift += 7) {
            const quint8 byte = quint8(in[i++]);
            z |= quint64(byte & 0x7f) << shift;
            if (!(byte & 0x80))
                return qint64(z >> 1) ^ -qint64(z & 1);
        }
        ok = false;
        return 0;
    };
    qint64 x = 0, y = 0, p = 0;
    while (i < in.size()) {
        bool ok = true;
        x += get(ok); y += get(ok); p += get(ok);
        if (!ok)
            break;
        out.append({float(x / 100.0), float(y / 100.0), float(p / 1000.0)});
    }
    return out;
}

QJsonObject toJson(const Stroke &stroke) {
    return {{"id", QString::number(stroke.id)},
            {"tool", stroke.tool == Tool::Highlighter ? "highlighter" : "pen"},
            {"color", stroke.color.name()},
            {"width", stroke.width},
            {"data", encodeSamples(stroke.samples)}};
}

StrokePtr fromJson(const QJsonObject &o) {
    auto s = std::make_shared<Stroke>();
    s->id = o.value("id").toString().toULongLong();
    s->tool = o.value("tool").toString() == "highlighter" ? Tool::Highlighter : Tool::Pen;
    s->color = QColor(o.value("color").toString());
    if (!s->color.isValid())
        s->color = QColor(0x18, 0x18, 0x1c);
    s->width = std::clamp(float(o.value("width").toDouble(2.5)), 0.1f, 100.f);
    if (o.contains("data")) {
        s->samples = decodeSamples(o.value("data").toString());
    } else {
        // Format 1: a flat [x, y, p, ...] array.
        const QJsonArray pts = o.value("points").toArray();
        for (int i = 0; i + 2 < pts.size(); i += 3)
            s->samples.append({float(pts[i].toDouble()), float(pts[i + 1].toDouble()), float(pts[i + 2].toDouble())});
    }
    if (s->samples.isEmpty())
        return nullptr;
    s->finalize();
    return s;
}

QByteArray pdfPath(const QPainterPath &path) {
    QByteArray out;
    out.reserve(path.elementCount() * 14);
    bool open = false;
    for (int i = 0; i < path.elementCount(); ++i) {
        const auto e = path.elementAt(i);
        switch (e.type) {
        case QPainterPath::MoveToElement:
            if (open) out += "h\n";
            out += num(e.x) + ' ' + num(e.y) + " m\n";
            open = true;
            break;
        case QPainterPath::LineToElement:
            out += num(e.x) + ' ' + num(e.y) + " l\n";
            break;
        case QPainterPath::CurveToElement: {
            const auto c2 = path.elementAt(i + 1), end = path.elementAt(i + 2);
            out += num(e.x) + ' ' + num(e.y) + ' ' + num(c2.x) + ' ' + num(c2.y) + ' ' + num(end.x) + ' ' +
                   num(end.y) + " c\n";
            i += 2;
            break;
        }
        default:
            break;
        }
    }
    if (open) out += "h\n";
    return out;
}
}
