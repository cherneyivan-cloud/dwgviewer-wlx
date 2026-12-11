// build.rs - turn an acadrust CadDocument into the plugin's primitive model.

use std::collections::HashMap;

use acadrust::entities::hatch::{BoundaryEdge, BoundaryPath};
use acadrust::{CadDocument, Color, EntityType};

use crate::model::*;

fn layer_color(doc: &CadDocument, name: &str) -> u32 {
    if let Some(l) = doc.layers.get(name) {
        match l.color {
            Color::Rgb { r, g, b } => colorref(r, g, b),
            Color::Index(i) => {
                if i == 0 {
                    0x00FFFFFF
                } else {
                    aci_color(i as i32)
                }
            }
            _ => 0x00FFFFFF,
        }
    } else {
        0x00FFFFFF
    }
}

fn layer_off(doc: &CadDocument, name: &str) -> bool {
    doc.layers
        .get(name)
        .map(|l| l.is_off() || l.is_frozen())
        .unwrap_or(false)
}

fn ent_color(doc: &CadDocument, c: &acadrust::entities::EntityCommon) -> u32 {
    match c.color {
        Color::Rgb { r, g, b } => colorref(r, g, b),
        Color::ByLayer => layer_color(doc, &c.layer),
        Color::Index(i) => {
            if i == 0 {
                0x00FFFFFF
            } else {
                aci_color(i as i32)
            }
        }
        _ => 0x00FFFFFF,
    }
}

fn add_insert(b: &mut Block, index: &HashMap<String, i32>, block_name: &str, pos: Pt, sx: f64, sy: f64, rot: f64) {
    let target = index.get(block_name).copied().unwrap_or(-1);
    let mut r = Insert::default();
    r.pos = pos;
    r.scale = [
        if sx.abs() < 1e-12 { 1.0 } else { sx },
        if sy.abs() < 1e-12 { 1.0 } else { sy },
    ];
    r.rot = rot;
    r.target = target;
    if !is_fin(r.pos.x) || !is_fin(r.pos.y) || !is_fin(r.rot) {
        r.target = -1;
    }
    if !is_fin(r.scale[0]) || !is_fin(r.scale[1]) {
        r.target = -1;
    }
    b.inserts.push(r);
}

fn hatch_arc_pt(cx: f64, cy: f64, r: f64, sgn: f64, a: f64) -> Pt {
    Pt {
        x: cx + r * (sgn * a).cos(),
        y: cy + r * (sgn * a).sin(),
    }
}

fn hatch_ell_pt(cx: f64, cy: f64, ex: f64, ey: f64, ratio: f64, sgn: f64, t: f64) -> Pt {
    let (s, c) = (sgn * t).sin_cos();
    Pt {
        x: cx + ex * c - ey * ratio * s,
        y: cy + ey * c + ex * ratio * s,
    }
}

fn hatch_pick_sign(p1: Pt, p2: Pt, last: Pt, have: bool, is_ccw: bool) -> f64 {
    if !have {
        return if is_ccw { 1.0 } else { -1.0 };
    }
    let d1 = (p1.x - last.x) * (p1.x - last.x) + (p1.y - last.y) * (p1.y - last.y);
    let d2 = (p2.x - last.x) * (p2.x - last.x) + (p2.y - last.y) * (p2.y - last.y);
    if d2 < d1 {
        -1.0
    } else {
        1.0
    }
}

fn hatch_sweep(a0: f64, a1: f64) -> f64 {
    let mut sweep = a1 - a0;
    while sweep < 0.0 {
        sweep += 2.0 * std::f64::consts::PI;
    }
    while sweep >= 2.0 * std::f64::consts::PI {
        sweep -= 2.0 * std::f64::consts::PI;
    }
    if sweep < 1e-12 {
        sweep = 2.0 * std::f64::consts::PI;
    }
    sweep
}

fn hatch_arc_add(
    cx: f64,
    cy: f64,
    r: f64,
    a0: f64,
    a1: f64,
    sgn: f64,
    skip_first: bool,
) -> Vec<Pt> {
    let mut out = Vec::new();
    if !is_fin(cx) || !is_fin(cy) || !is_fin(r) || r <= 0.0 || !is_fin(a0) || !is_fin(a1) {
        return out;
    }
    let sweep = hatch_sweep(a0, a1);
    let mut steps = (sweep / (std::f64::consts::PI / 30.0)) as i32 + 1;
    if steps < 2 {
        steps = 2;
    }
    if steps > 240 {
        steps = 240;
    }
    let i0 = if skip_first && steps > 1 { 1 } else { 0 };
    for i in i0..=steps {
        let a = a0 + sweep * (i as f64) / (steps as f64);
        out.push(hatch_arc_pt(cx, cy, r, sgn, a));
    }
    out
}

fn hatch_ell_add(
    cx: f64,
    cy: f64,
    ex: f64,
    ey: f64,
    ratio: f64,
    a0: f64,
    a1: f64,
    sgn: f64,
    skip_first: bool,
) -> Vec<Pt> {
    let mut out = Vec::new();
    if !is_fin(cx) || !is_fin(cy) || !is_fin(ex) || !is_fin(ey) {
        return out;
    }
    let ratio = if ratio > 0.0 { ratio } else { 1.0 };
    let sweep = hatch_sweep(a0, a1);
    let mut steps = (sweep / (std::f64::consts::PI / 30.0)) as i32 + 1;
    if steps < 2 {
        steps = 2;
    }
    if steps > 240 {
        steps = 240;
    }
    let i0 = if skip_first && steps > 1 { 1 } else { 0 };
    for i in i0..=steps {
        let t = a0 + sweep * (i as f64) / (steps as f64);
        out.push(hatch_ell_pt(cx, cy, ex, ey, ratio, sgn, t));
    }
    out
}

fn path_is_polyline(path: &BoundaryPath) -> bool {
    path.edges.len() == 1 && matches!(path.edges[0], BoundaryEdge::Polyline(_))
}

fn hatch_path_polyline(b: &mut Block, path: &BoundaryPath, color: u32, pen: u8) {
    if let Some(BoundaryEdge::Polyline(pl)) = path.edges.first() {
        let n = pl.vertices.len();
        if n < 2 {
            return;
        }
        let mut pts = Vec::with_capacity(n);
        let mut bul = Vec::with_capacity(n);
        for v in &pl.vertices {
            pts.push(Pt { x: v.x, y: v.y });
            bul.push(v.z);
        }
        b.emit_polyline_bulge(&pts, Some(&bul), pl.is_closed, color, pen);
    }
}

fn hatch_path_segs(b: &mut Block, path: &BoundaryPath, color: u32, pen: u8) {
    let mut last = Pt { x: 0.0, y: 0.0 };
    let mut have = false;
    for e in &path.edges {
        match e {
            BoundaryEdge::Line(l) => {
                b.emit_line(l.start.x, l.start.y, l.end.x, l.end.y, color, pen);
                last = Pt {
                    x: l.end.x,
                    y: l.end.y,
                };
                have = true;
            }
            BoundaryEdge::CircularArc(a) => {
                let p1 = hatch_arc_pt(a.center.x, a.center.y, a.radius, 1.0, a.start_angle);
                let p2 = hatch_arc_pt(a.center.x, a.center.y, a.radius, -1.0, a.start_angle);
                let sgn = hatch_pick_sign(p1, p2, last, have, a.counter_clockwise);
                let m = hatch_arc_add(
                    a.center.x,
                    a.center.y,
                    a.radius,
                    a.start_angle,
                    a.end_angle,
                    sgn,
                    false,
                );
                if m.len() >= 2 {
                    b.emit_polygon(&m, color, pen, 0);
                }
                if let Some(l) = m.last() {
                    last = *l;
                    have = true;
                }
            }
            BoundaryEdge::EllipticArc(a) => {
                /* major_axis_endpoint is relative to the centre */
                let ex = a.major_axis_endpoint.x;
                let ey = a.major_axis_endpoint.y;
                let p1 = hatch_ell_pt(
                    a.center.x,
                    a.center.y,
                    ex,
                    ey,
                    a.minor_axis_ratio,
                    1.0,
                    a.start_angle,
                );
                let p2 = hatch_ell_pt(
                    a.center.x,
                    a.center.y,
                    ex,
                    ey,
                    a.minor_axis_ratio,
                    -1.0,
                    a.start_angle,
                );
                let sgn = hatch_pick_sign(p1, p2, last, have, a.counter_clockwise);
                let m = hatch_ell_add(
                    a.center.x,
                    a.center.y,
                    ex,
                    ey,
                    a.minor_axis_ratio,
                    a.start_angle,
                    a.end_angle,
                    sgn,
                    false,
                );
                if m.len() >= 2 {
                    b.emit_polygon(&m, color, pen, 0);
                }
                if let Some(l) = m.last() {
                    last = *l;
                    have = true;
                }
            }
            BoundaryEdge::Spline(s) => {
                if s.control_points.len() >= 2 {
                    let m: Vec<Pt> = s
                        .control_points
                        .iter()
                        .take(2000)
                        .map(|p| Pt { x: p.x, y: p.y })
                        .collect();
                    b.emit_polygon(&m, color, pen, 0);
                }
            }
            BoundaryEdge::Polyline(_) => {}
        }
    }
}

fn hatch_loop_pts(path: &BoundaryPath) -> Vec<Pt> {
    const CAP: usize = 4096;
    let mut pts: Vec<Pt> = Vec::new();
    if path_is_polyline(path) {
        if let BoundaryEdge::Polyline(pl) = &path.edges[0] {
            let np = pl.vertices.len();
            if np < 2 {
                return pts;
            }
            for i in 0..np {
                if pts.len() >= CAP {
                    break;
                }
                let v = pl.vertices[i];
                pts.push(Pt { x: v.x, y: v.y });
                let bg = v.z;
                if bg != 0.0 && pts.len() < CAP - 2 {
                    let a = Pt { x: v.x, y: v.y };
                    let nx = pl.vertices[(i + 1) % np];
                    let c = Pt { x: nx.x, y: nx.y };
                    if let Some((cx, cy, r, t0, span)) = bulge_to_arc(a, c, bg) {
                        let aspan = span.abs();
                        let mut steps = (aspan / (std::f64::consts::PI / 30.0)) as i32 + 1;
                        if steps < 2 {
                            steps = 2;
                        }
                        if steps > 240 {
                            steps = 240;
                        }
                        for k in 1..=steps {
                            if pts.len() >= CAP {
                                break;
                            }
                            let t = t0 + span * (k as f64) / (steps as f64);
                            pts.push(Pt {
                                x: cx + r * t.cos(),
                                y: cy + r * t.sin(),
                            });
                        }
                    }
                }
            }
        }
    } else {
        let mut last = Pt { x: 0.0, y: 0.0 };
        let mut have = false;
        for e in &path.edges {
            if pts.len() >= CAP {
                break;
            }
            match e {
                BoundaryEdge::Line(l) => {
                    pts.push(Pt {
                        x: l.start.x,
                        y: l.start.y,
                    });
                    last = Pt {
                        x: l.end.x,
                        y: l.end.y,
                    };
                    have = true;
                }
                BoundaryEdge::CircularArc(a) => {
                    let p1 = hatch_arc_pt(a.center.x, a.center.y, a.radius, 1.0, a.start_angle);
                    let p2 = hatch_arc_pt(a.center.x, a.center.y, a.radius, -1.0, a.start_angle);
                    let sgn = hatch_pick_sign(p1, p2, last, have, a.counter_clockwise);
                    let m = hatch_arc_add(
                        a.center.x,
                        a.center.y,
                        a.radius,
                        a.start_angle,
                        a.end_angle,
                        sgn,
                        false,
                    );
                    if pts.len() + m.len() <= CAP {
                        pts.extend(m.iter().copied());
                        if let Some(l) = m.last() {
                            last = *l;
                            have = true;
                        }
                    }
                }
                BoundaryEdge::EllipticArc(a) => {
                    let ex = a.major_axis_endpoint.x;
                    let ey = a.major_axis_endpoint.y;
                    let p1 = hatch_ell_pt(
                        a.center.x,
                        a.center.y,
                        ex,
                        ey,
                        a.minor_axis_ratio,
                        1.0,
                        a.start_angle,
                    );
                    let p2 = hatch_ell_pt(
                        a.center.x,
                        a.center.y,
                        ex,
                        ey,
                        a.minor_axis_ratio,
                        -1.0,
                        a.start_angle,
                    );
                    let sgn = hatch_pick_sign(p1, p2, last, have, a.counter_clockwise);
                    let m = hatch_ell_add(
                        a.center.x,
                        a.center.y,
                        ex,
                        ey,
                        a.minor_axis_ratio,
                        a.start_angle,
                        a.end_angle,
                        sgn,
                        false,
                    );
                    if pts.len() + m.len() <= CAP {
                        pts.extend(m.iter().copied());
                        if let Some(l) = m.last() {
                            last = *l;
                            have = true;
                        }
                    }
                }
                BoundaryEdge::Spline(s) => {
                    for p in s.control_points.iter().take(64) {
                        if pts.len() >= CAP {
                            break;
                        }
                        pts.push(Pt { x: p.x, y: p.y });
                    }
                    if let Some(l) = pts.last() {
                        last = *l;
                        have = true;
                    }
                }
                BoundaryEdge::Polyline(_) => {}
            }
        }
    }
    pts
}

fn emit_hatch(b: &mut Block, h: &acadrust::entities::hatch::Hatch, color: u32, pen: u8) {
    if h.paths.is_empty() {
        return;
    }
    let np = h.paths.len().min(10000);

    let mut fill: Vec<Pt> = Vec::new();
    for i in 0..np {
        let p = hatch_loop_pts(&h.paths[i]);
        if p.len() >= 3 {
            fill = p;
            break;
        }
    }
    if fill.len() >= 3 {
        let mut style: u8 = 1; // solid
        if !h.is_solid {
            let a = (h.pattern_angle.abs() * 180.0 / std::f64::consts::PI) % 180.0;
            style = if a < 22.5 || a >= 157.5 {
                4
            } else if a < 67.5 {
                2
            } else if a < 112.5 {
                5
            } else {
                3
            };
            if h.is_double {
                style = 6;
            }
        }
        b.emit_polygon(&fill, color, pen, style);
    }

    for path in h.paths.iter().take(np) {
        if path_is_polyline(path) {
            hatch_path_polyline(b, path, color, pen);
        } else {
            hatch_path_segs(b, path, color, pen);
        }
    }
}

fn emit_spline(
    b: &mut Block,
    spl: &acadrust::entities::spline::Spline,
    color: u32,
    pen: u8,
) {
    let n = spl.control_points.len();
    if n < 2 {
        return;
    }
    let mut deg = spl.degree;
    if deg < 1 || deg > 6 {
        deg = 3;
    }
    let deg = deg as usize;
    let m = n + deg + 1;
    let knots: Vec<f64> = if spl.knots.len() == m {
        spl.knots.clone()
    } else {
        (0..m)
            .map(|i| {
                if i <= deg {
                    0.0
                } else if i >= n {
                    1.0
                } else {
                    (i - deg) as f64 / (n - deg) as f64
                }
            })
            .collect()
    };
    let num_knots = knots.len();
    let u0 = knots[deg];
    let mut u1 = knots[n];
    if u1 <= u0 {
        u1 = u0 + 1.0;
    }
    let mut steps = n * 8;
    if steps < 24 {
        steps = 24;
    }
    if steps > 2000 {
        steps = 2000;
    }
    let mut d = [[0.0f64; 2]; 32];
    let mut dd = [0i32; 32];
    let mut pts: Vec<Pt> = Vec::new();
    for i0 in 0..=steps {
        let u = u0 + (u1 - u0) * (i0 as f64) / (steps as f64);
        let mut k = deg;
        for j in deg..(num_knots - 1) {
            if u >= knots[j] && u < knots[j + 1] {
                k = j;
                break;
            }
        }
        if u >= knots[num_knots - 1] {
            k = n - 1;
        }
        if k > n - 1 {
            k = n - 1;
        }
        if k < deg {
            k = deg;
        }
        let w = deg;
        for j in 0..=w {
            let abs = k as i64 - deg as i64 + j as i64;
            if abs >= 0 && (abs as usize) < n {
                d[j][0] = spl.control_points[abs as usize].x;
                d[j][1] = spl.control_points[abs as usize].y;
                dd[j] = 1;
            } else {
                dd[j] = 0;
            }
        }
        for r in 1..=deg {
            for i in (k - deg + r)..=k {
                let idx = i - (k - deg);
                if idx == 0 || idx > w {
                    continue;
                }
                let denom = knots[i + deg - r + 1] - knots[i];
                let alpha = if denom != 0.0 {
                    (u - knots[i]) / denom
                } else {
                    0.0
                };
                d[idx][0] = (1.0 - alpha) * d[idx - 1][0] + alpha * d[idx][0];
                d[idx][1] = (1.0 - alpha) * d[idx - 1][1] + alpha * d[idx][1];
                dd[idx] = 1;
            }
        }
        if dd[w] != 0 {
            pts.push(Pt {
                x: d[w][0],
                y: d[w][1],
            });
        }
    }
    if pts.len() >= 2 {
        b.emit_polygon(&pts, color, pen, 0);
    }
}

fn emit_multileader(
    b: &mut Block,
    ml: &acadrust::entities::multileader::MultiLeader,
    color: u32,
    pen: u8,
) {
    let ctx = &ml.context;
    for root in &ctx.leader_roots {
        for line in &root.lines {
            if line.points.len() >= 2 {
                let pts: Vec<Pt> = line
                    .points
                    .iter()
                    .map(|p| Pt { x: p.x, y: p.y })
                    .collect();
                b.emit_polygon(&pts, color, pen, 0);
            }
        }
    }
    if ctx.has_text_contents && !ctx.text_string.is_empty() {
        let h = if ctx.text_height > 0.0 {
            ctx.text_height
        } else {
            0.0
        };
        let rot = if ctx.text_rotation != 0.0 {
            ctx.text_rotation
        } else {
            ctx.text_direction.y.atan2(ctx.text_direction.x)
        };
        let lsf = if ctx.line_spacing_factor > 0.0 {
            ctx.line_spacing_factor
        } else {
            1.0
        };
        b.emit_text_wrap(
            Pt {
                x: ctx.text_location.x,
                y: ctx.text_location.y,
            },
            h,
            rot,
            &ctx.text_string,
            color,
            0.0,
            0,
            lsf,
            1.0,
        );
    }
}

fn emit_entity(doc: &CadDocument, b: &mut Block, e: &EntityType, index: &HashMap<String, i32>) {
    let common = e.as_entity().common();
    if layer_off(doc, &common.layer) {
        return;
    }
    let color = ent_color(doc, common);
    let pen = pen_from_name(&common.linetype);

    match e {
        EntityType::Line(l) => b.emit_line(l.start.x, l.start.y, l.end.x, l.end.y, color, pen),
        EntityType::Circle(c) => b.emit_arc_pts(
            c.center.x,
            c.center.y,
            c.radius,
            0.0,
            2.0 * std::f64::consts::PI,
            color,
            pen,
        ),
        EntityType::Arc(a) => b.emit_arc_pts(
            a.center.x,
            a.center.y,
            a.radius,
            a.start_angle,
            a.end_angle,
            color,
            pen,
        ),
        EntityType::Ellipse(el) => {
            let majx = el.major_axis.x;
            let majy = el.major_axis.y;
            let mut ratio = el.minor_axis_ratio;
            if !(ratio > 0.0 && ratio <= 1.0) {
                ratio = 1.0;
            }
            let mut a0 = el.start_parameter;
            let mut a1 = el.end_parameter;
            if !is_fin(a0) || !is_fin(a1) {
                a0 = 0.0;
                a1 = 2.0 * std::f64::consts::PI;
            }
            let mut span = a1 - a0;
            while span < 0.0 {
                span += 2.0 * std::f64::consts::PI;
            }
            while span > 2.0 * std::f64::consts::PI {
                span -= 2.0 * std::f64::consts::PI;
            }
            if span < 1e-9 {
                span = 2.0 * std::f64::consts::PI;
            }
            let mut n = (span / (std::f64::consts::PI / 24.0)) as i32 + 2;
            if n < 8 {
                n = 8;
            }
            if n > 400 {
                n = 400;
            }
            let mx = -majy * ratio;
            let my = majx * ratio;
            let mut pts = Vec::with_capacity(n as usize);
            for i in 0..n {
                let t = a0 + span * (i as f64) / ((n - 1) as f64);
                let (s, c) = t.sin_cos();
                pts.push(Pt {
                    x: el.center.x + majx * c + mx * s,
                    y: el.center.y + majy * c + my * s,
                });
            }
            b.emit_polygon(&pts, color, pen, 0);
        }
        EntityType::Point(p) => b.emit_point(p.location.x, p.location.y, color),
        EntityType::LwPolyline(lw) => {
            let mut pts = Vec::with_capacity(lw.vertices.len());
            let mut bulges = Vec::with_capacity(lw.vertices.len());
            for v in &lw.vertices {
                pts.push(Pt {
                    x: v.location.x,
                    y: v.location.y,
                });
                bulges.push(v.bulge);
            }
            b.emit_polyline_bulge(&pts, Some(&bulges), lw.is_closed, color, pen);
        }
        EntityType::Polyline(p) => {
            let mut pts = Vec::with_capacity(p.vertices.len());
            for v in &p.vertices {
                pts.push(Pt {
                    x: v.location.x,
                    y: v.location.y,
                });
            }
            b.emit_polyline_bulge(&pts, None, p.flags.is_closed(), color, pen);
        }
        EntityType::Polyline2D(p) => {
            let mut pts = Vec::with_capacity(p.vertices.len());
            let mut bul = Vec::with_capacity(p.vertices.len());
            for v in &p.vertices {
                pts.push(Pt {
                    x: v.location.x,
                    y: v.location.y,
                });
                bul.push(v.bulge);
            }
            b.emit_polyline_bulge(&pts, Some(&bul), p.flags.is_closed(), color, pen);
        }
        EntityType::Polyline3D(p) => {
            let mut pts = Vec::with_capacity(p.vertices.len());
            for v in &p.vertices {
                pts.push(Pt {
                    x: v.position.x,
                    y: v.position.y,
                });
            }
            b.emit_polyline_bulge(&pts, None, false, color, pen);
        }
        EntityType::Hatch(h) => emit_hatch(b, h, color, pen),
        EntityType::Spline(s) => emit_spline(b, s, color, pen),
        EntityType::Leader(l) => {
            let pts: Vec<Pt> = l
                .vertices
                .iter()
                .map(|p| Pt { x: p.x, y: p.y })
                .collect();
            b.emit_polyline_bulge(&pts, None, false, color, pen);
        }
        EntityType::MultiLeader(ml) => emit_multileader(b, ml, color, pen),
        EntityType::Text(t) => {
            let wf = t.width_factor;
            b.emit_text_wrap(
                Pt {
                    x: t.insertion_point.x,
                    y: t.insertion_point.y,
                },
                t.height,
                t.rotation,
                &t.value,
                color,
                0.0,
                0,
                1.0,
                wf,
            );
        }
        EntityType::MText(m) => {
            let rot = match m.dwg_x_direction {
                Some(d) if is_fin(d.x) && is_fin(d.y) => d.y.atan2(d.x),
                _ => m.rotation,
            };
            let attach = m.attachment_point as i32;
            let lsf = if m.line_spacing_factor > 0.0 {
                m.line_spacing_factor
            } else {
                1.0
            };
            let wf = doc
                .text_styles
                .get(&m.style)
                .map(|s| s.width_factor)
                .unwrap_or(1.0);
            b.emit_text_wrap(
                Pt {
                    x: m.insertion_point.x,
                    y: m.insertion_point.y,
                },
                m.height,
                rot,
                &m.value,
                color,
                m.rectangle_width,
                attach,
                lsf,
                wf,
            );
        }
        EntityType::Solid(s) => {
            let pts = [
                Pt { x: s.first_corner.x, y: s.first_corner.y },
                Pt { x: s.second_corner.x, y: s.second_corner.y },
                Pt { x: s.third_corner.x, y: s.third_corner.y },
                Pt { x: s.fourth_corner.x, y: s.fourth_corner.y },
            ];
            b.emit_polygon(&pts, color, pen, 1);
        }
        EntityType::Insert(i) => {
            add_insert(
                b,
                index,
                &i.block_name,
                Pt {
                    x: i.insert_point.x,
                    y: i.insert_point.y,
                },
                i.x_scale(),
                i.y_scale(),
                i.rotation,
            );
            // MINSERT rows/columns: repeat like the C code does
            let rows = i.row_count.max(1) as usize;
            let cols = i.column_count.max(1) as usize;
            if rows > 1 || cols > 1 {
                let (cr, sr) = i.rotation.sin_cos();
                for r in 0..rows {
                    for c in 0..cols {
                        if r == 0 && c == 0 {
                            continue;
                        }
                        let dx = c as f64 * i.column_spacing;
                        let dy = r as f64 * i.row_spacing;
                        let px = i.insert_point.x + dx * cr - dy * sr;
                        let py = i.insert_point.y + dx * sr + dy * cr;
                        add_insert(
                            b,
                            index,
                            &i.block_name,
                            Pt { x: px, y: py },
                            i.x_scale(),
                            i.y_scale(),
                            i.rotation,
                        );
                    }
                }
            }
        }
        EntityType::Dimension(d) => {
            let base = d.base();
            add_insert(
                b,
                index,
                &base.block_name,
                Pt { x: 0.0, y: 0.0 },
                1.0,
                1.0,
                0.0,
            );
        }
        _ => {}
    }
}

fn block_content(m: &Model, i: i32) -> i64 {
    if i < 0 || i as usize >= m.blocks.len() {
        return 0;
    }
    let b = &m.blocks[i as usize];
    (b.prims.len() + b.inserts.len()) as i64
}

fn pick_render_block(m: &Model, ms: i32, ps: i32) -> i32 {
    let mut pick = if ms >= 0 { ms } else { ps };
    if pick < 0 && !m.blocks.is_empty() {
        pick = 0;
    }
    if pick >= 0 && block_content(m, pick) == 0 {
        if ps >= 0 && block_content(m, ps) > 0 {
            pick = ps;
        } else {
            let mut bestb = pick;
            let mut best = block_content(m, bestb);
            for i in 0..m.blocks.len() as i32 {
                let c = block_content(m, i);
                if c > best {
                    best = c;
                    bestb = i;
                }
            }
            pick = bestb;
        }
    }
    pick
}

pub fn build(doc: &CadDocument, version: &str) -> Model {
    let names: Vec<String> = doc.block_records.iter().map(|b| b.name.clone()).collect();
    let index: HashMap<String, i32> = names
        .iter()
        .enumerate()
        .map(|(i, n)| (n.clone(), i as i32))
        .collect();

    let mut model = Model::default();
    model.version = version.to_string();
    model.obj_count = doc.entities().count() as u32;

    for (i, name) in names.iter().enumerate() {
        let mut blk = Block {
            id: i as i32,
            ..Default::default()
        };
        for e in doc.entities_in_block(name) {
            emit_entity(doc, &mut blk, e, &index);
        }
        model.blocks.push(blk);
    }
    model.n_texts = model.blocks.iter().map(|b| b.n_texts).sum();

    let ms = index.get("*Model_Space").copied().unwrap_or(-1);
    let ps = index.get("*Paper_Space").copied().unwrap_or(-1);
    model.render_block = pick_render_block(&model, ms, ps);

    if model.render_block >= 0 {
        let xf = XForm::identity();
        model.block_extents(model.render_block, &xf, 0);
        if model.xmin < model.xmax && model.ymin < model.ymax {
            model.has_content = true;
        }
        if model.xmax - model.xmin < 1e-12 {
            model.has_content = false;
        }
    }
    model
}
