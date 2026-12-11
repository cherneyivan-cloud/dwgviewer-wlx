// model.rs - primitive model mirroring the C plugin (src/model.c), so the
// same GDI renderer can draw it from the cache file.

use crate::aci::ACI;

pub const KP_POLY: u8 = 0;
pub const KP_TEXT: u8 = 1;
pub const KP_POINT: u8 = 2;

pub const DPS_SOLID: u8 = 0;
pub const DPS_DASH: u8 = 1;
pub const DPS_DOT: u8 = 2;
pub const DPS_DASHDOT: u8 = 3;
pub const DPS_DASHDOTDOT: u8 = 4;

pub const EXT_LIMIT: f64 = 1e9;
const PI: f64 = std::f64::consts::PI;

#[derive(Clone, Copy, Default, Debug)]
pub struct Pt {
    pub x: f64,
    pub y: f64,
}

#[derive(Default)]
pub struct Prim {
    pub kind: u8,
    pub fill: u8,
    pub pen: u8,
    pub color: u32,
    pub pts: Vec<Pt>,
    pub pos: Pt,
    pub height: f64,
    pub rot: f64,
    pub wrap: f64,
    pub attach: i32,
    pub linespace: f64,
    pub wf: f64,
    pub text: Option<String>,
}

#[derive(Default)]
pub struct Insert {
    pub pos: Pt,
    pub scale: [f64; 2],
    pub rot: f64,
    pub target: i32,
}

#[derive(Default)]
pub struct Block {
    pub id: i32,
    pub prims: Vec<Prim>,
    pub inserts: Vec<Insert>,
    pub n_texts: u32,
}

pub struct Model {
    pub version: String,
    pub obj_count: u32,
    pub n_texts: u32,
    pub render_block: i32,
    pub has_content: bool,
    pub xmin: f64,
    pub ymin: f64,
    pub xmax: f64,
    pub ymax: f64,
    pub blocks: Vec<Block>,
}

impl Default for Model {
    fn default() -> Self {
        Model {
            version: String::new(),
            obj_count: 0,
            n_texts: 0,
            render_block: -1,
            has_content: false,
            xmin: f64::MAX,
            ymin: f64::MAX,
            xmax: f64::MIN,
            ymax: f64::MIN,
            blocks: Vec::new(),
        }
    }
}

pub fn is_fin(v: f64) -> bool {
    v.is_finite()
}

pub fn colorref(r: u8, g: u8, b: u8) -> u32 {
    (r as u32) | ((g as u32) << 8) | ((b as u32) << 16)
}

pub fn aci_color(i: i32) -> u32 {
    if (0..=255).contains(&i) {
        ACI[i as usize]
    } else {
        0x00FFFFFF
    }
}

/// Strip MTEXT formatting codes the same way src/model.c:finish_text_w does.
pub fn clean_text(s: &str) -> String {
    let c: Vec<char> = s.chars().collect();
    let mut out = String::with_capacity(c.len());
    let mut i = 0usize;
    while i < c.len() {
        let ch = c[i];
        if ch == '{' || ch == '}' {
            i += 1;
            continue;
        }
        if ch == '\\' {
            let nx = *c.get(i + 1).unwrap_or(&'\0');
            match nx {
                'P' => {
                    out.push('\n');
                    i += 2;
                    continue;
                }
                '~' => {
                    out.push(' ');
                    i += 2;
                    continue;
                }
                '\\' => {
                    out.push('\\');
                    i += 2;
                    continue;
                }
                '{' => {
                    out.push('{');
                    i += 2;
                    continue;
                }
                '}' => {
                    out.push('}');
                    i += 2;
                    continue;
                }
                'U' | 'u' if c.get(i + 2) == Some(&'+') => {
                    let mut code: u32 = 0;
                    let mut ok = true;
                    for k in 0..4 {
                        let d = match c.get(i + 3 + k) {
                            Some(d) => *d,
                            None => {
                                ok = false;
                                break;
                            }
                        };
                        let v = match d {
                            '0'..='9' => d as u32 - '0' as u32,
                            'A'..='F' => d as u32 - 'A' as u32 + 10,
                            'a'..='f' => d as u32 - 'a' as u32 + 10,
                            _ => {
                                ok = false;
                                break;
                            }
                        };
                        code = (code << 4) | v;
                    }
                    if ok {
                        if let Some(ch2) = char::from_u32(code) {
                            out.push(ch2);
                        }
                        i += 7;
                        continue;
                    }
                }
                'S' | 's' => {
                    i += 2;
                    while i < c.len() && c[i] != ';' {
                        out.push(if c[i] == '^' || c[i] == '#' { '/' } else { c[i] });
                        i += 1;
                    }
                    if i < c.len() {
                        i += 1;
                    }
                    continue;
                }
                'A' | 'a' | 'C' | 'c' | 'F' | 'f' | 'H' | 'h' | 'Q' | 'q' | 'T' | 't'
                | 'W' | 'w' | 'p' => {
                    i += 2;
                    while i < c.len() && c[i] != ';' {
                        i += 1;
                    }
                    if i < c.len() {
                        i += 1;
                    }
                    continue;
                }
                _ => {
                    i += 2;
                    continue;
                }
            }
        }
        if ch == '%' && c.get(i + 1) == Some(&'%') {
            match c.get(i + 2) {
                Some('c') => {
                    out.push('\u{2300}');
                    i += 3;
                    continue;
                }
                Some('d') => {
                    out.push('\u{00B0}');
                    i += 3;
                    continue;
                }
                Some('p') => {
                    out.push('\u{00B1}');
                    i += 3;
                    continue;
                }
                Some('%') => {
                    out.push('%');
                    i += 3;
                    continue;
                }
                _ => {}
            }
        }
        out.push(ch);
        i += 1;
    }
    out
}

impl Block {
    pub fn emit_line(&mut self, x1: f64, y1: f64, x2: f64, y2: f64, color: u32, pen: u8) {
        if !is_fin(x1) || !is_fin(y1) || !is_fin(x2) || !is_fin(y2) {
            return;
        }
        let mut p = Prim::default();
        p.kind = KP_POLY;
        p.color = color;
        p.pen = pen;
        p.pts = vec![Pt { x: x1, y: y1 }, Pt { x: x2, y: y2 }];
        self.prims.push(p);
    }

    pub fn emit_polygon(&mut self, pts: &[Pt], color: u32, pen: u8, fill: u8) {
        if pts.len() < 2 {
            return;
        }
        if pts.iter().any(|p| !is_fin(p.x) || !is_fin(p.y)) {
            return;
        }
        let mut p = Prim::default();
        p.kind = KP_POLY;
        p.color = color;
        p.pen = pen;
        p.fill = fill;
        p.pts = pts.to_vec();
        self.prims.push(p);
    }

    pub fn emit_arc_pts(
        &mut self,
        cx: f64,
        cy: f64,
        r: f64,
        a0: f64,
        a1: f64,
        color: u32,
        pen: u8,
    ) {
        if !is_fin(cx) || !is_fin(cy) || !is_fin(r) || r <= 0.0 || !is_fin(a0) || !is_fin(a1) {
            return;
        }
        let mut span = a1 - a0;
        while span < 0.0 {
            span += 2.0 * PI;
        }
        while span > 2.0 * PI {
            span -= 2.0 * PI;
        }
        let mut n = (span / (PI / 30.0)) as i32 + 2;
        if n < 4 {
            n = 4;
        }
        if n > 480 {
            n = 480;
        }
        let mut pts = Vec::with_capacity(n as usize);
        for i in 0..n {
            let a = a0 + span * (i as f64) / ((n - 1) as f64);
            pts.push(Pt {
                x: cx + r * a.cos(),
                y: cy + r * a.sin(),
            });
        }
        self.emit_polygon(&pts, color, pen, 0);
    }

    pub fn emit_arc_signed(
        &mut self,
        cx: f64,
        cy: f64,
        r: f64,
        a0: f64,
        span: f64,
        color: u32,
        pen: u8,
    ) {
        if !is_fin(cx) || !is_fin(cy) || !is_fin(r) || r <= 0.0 || !is_fin(a0) || !is_fin(span) {
            return;
        }
        let aspan = span.abs();
        if aspan < 1e-12 {
            return;
        }
        let mut n = (aspan / (PI / 30.0)) as i32 + 2;
        if n < 4 {
            n = 4;
        }
        if n > 480 {
            n = 480;
        }
        let mut pts = Vec::with_capacity(n as usize);
        for i in 0..n {
            let a = a0 + span * (i as f64) / ((n - 1) as f64);
            pts.push(Pt {
                x: cx + r * a.cos(),
                y: cy + r * a.sin(),
            });
        }
        self.emit_polygon(&pts, color, pen, 0);
    }

    pub fn emit_point(&mut self, x: f64, y: f64, color: u32) {
        if !is_fin(x) || !is_fin(y) {
            return;
        }
        let mut p = Prim::default();
        p.kind = KP_POINT;
        p.color = color;
        p.pts = vec![Pt { x, y }];
        self.prims.push(p);
    }

    pub fn emit_polyline_bulge(
        &mut self,
        pts: &[Pt],
        bulges: Option<&[f64]>,
        closed: bool,
        color: u32,
        pen: u8,
    ) {
        let n = pts.len();
        if n < 2 || pts.iter().any(|p| !is_fin(p.x) || !is_fin(p.y)) {
            return;
        }
        let segs = if closed { n } else { n - 1 };
        for i in 0..segs {
            let i0 = i;
            let i1 = if closed { (i + 1) % n } else { i + 1 };
            let b = bulges.map(|v| v.get(i0).copied().unwrap_or(0.0)).unwrap_or(0.0);
            if b != 0.0 {
                if let Some((cx, cy, r, a0, span)) = bulge_to_arc(pts[i0], pts[i1], b) {
                    self.emit_arc_signed(cx, cy, r, a0, span, color, pen);
                    continue;
                }
            }
            self.emit_line(pts[i0].x, pts[i0].y, pts[i1].x, pts[i1].y, color, pen);
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub fn emit_text_wrap(
        &mut self,
        pos: Pt,
        mut height: f64,
        rot: f64,
        text: &str,
        color: u32,
        wrap: f64,
        attach: i32,
        linespace: f64,
        wf: f64,
    ) {
        if height <= 0.0 || height > 1e12 {
            height = 1e-5;
        }
        if !is_fin(height) || !is_fin(pos.x) || !is_fin(pos.y) {
            return;
        }
        let wf = if !is_fin(wf) || wf < 0.01 || wf > 100.0 {
            1.0
        } else {
            wf
        };
        let s = clean_text(text);
        if s.is_empty() {
            return;
        }
        let mut p = Prim::default();
        p.kind = KP_TEXT;
        p.color = color;
        p.pos = pos;
        p.height = height;
        p.rot = rot;
        p.wrap = if is_fin(wrap) && wrap > 0.0 { wrap } else { 0.0 };
        p.attach = if (1..=9).contains(&attach) { attach } else { 0 };
        p.linespace = if is_fin(linespace) && linespace > 0.0 {
            linespace
        } else {
            1.0
        };
        p.wf = wf;
        p.text = Some(s);
        self.prims.push(p);
        self.n_texts += 1;
    }
}

/// Bulge -> arc (centre, radius, start angle, signed span), ported from the C
/// implementation.
pub fn bulge_to_arc(
    p0: Pt,
    p1: Pt,
    b: f64,
) -> Option<(f64, f64, f64, f64, f64)> {
    if !is_fin(b) || b == 0.0 {
        return None;
    }
    let dx = p1.x - p0.x;
    let dy = p1.y - p0.y;
    let c = (dx * dx + dy * dy).sqrt();
    if !(c > 1e-12) {
        return None;
    }
    let theta = 4.0 * b.atan();
    if !is_fin(theta) || theta.abs() < 1e-12 {
        return None;
    }
    let rr = c / (2.0 * (theta / 2.0).sin());
    if !is_fin(rr) {
        return None;
    }
    let r = rr.abs();
    let sag = b.abs() * c / 2.0;
    let h = r - sag;
    let perpx = -dy / c;
    let perpy = dx / c;
    let sign = if b > 0.0 { 1.0 } else { -1.0 };
    let mx = (p0.x + p1.x) / 2.0;
    let my = (p0.y + p1.y) / 2.0;
    let cx = mx + sign * perpx * h;
    let cy = my + sign * perpy * h;
    let a0 = (p0.y - cy).atan2(p0.x - cx);
    Some((cx, cy, r, a0, theta))
}

/// Linetype name -> GDI pen style (same table as src/model.c).
pub fn pen_from_name(name: &str) -> u8 {
    let n = name.trim().to_ascii_lowercase();
    match n.as_str() {
        "hidden" | "dashed" | "dashed2" => DPS_DASH,
        "center" | "center2" | "dashdot" | "dashdot2" | "border" => DPS_DASHDOT,
        "phantom" | "divide" => DPS_DASHDOTDOT,
        "dot" | "dot2" => DPS_DOT,
        _ => DPS_SOLID,
    }
}

/// 2D affine transform identical to XForm in src/draw.c.
#[derive(Clone, Copy)]
pub struct XForm {
    pub a: f64,
    pub b: f64,
    pub c: f64,
    pub d: f64,
    pub e: f64,
    pub f: f64,
}

impl Default for XForm {
    fn default() -> Self {
        XForm {
            a: 1.0,
            b: 0.0,
            c: 0.0,
            d: 1.0,
            e: 0.0,
            f: 0.0,
        }
    }
}

impl XForm {
    pub fn identity() -> Self {
        XForm::default()
    }

    /// self = t ??? self
    pub fn mul(&mut self, t: &XForm) {
        let a = t.a * self.a + t.c * self.b;
        let b = t.b * self.a + t.d * self.b;
        let c = t.a * self.c + t.c * self.d;
        let d = t.b * self.c + t.d * self.d;
        let e = t.a * self.e + t.c * self.f + t.e;
        let f = t.b * self.e + t.d * self.f + t.f;
        self.a = a;
        self.b = b;
        self.c = c;
        self.d = d;
        self.e = e;
        self.f = f;
    }

    pub fn translate(&mut self, x: f64, y: f64) {
        let n = XForm {
            e: x,
            f: y,
            ..XForm::default()
        };
        self.mul(&n);
    }

    pub fn rotate(&mut self, rad: f64) {
        let (s, c) = rad.sin_cos();
        let n = XForm {
            a: c,
            b: s,
            c: -s,
            d: c,
            e: 0.0,
            f: 0.0,
        };
        self.mul(&n);
    }

    pub fn scale(&mut self, sx: f64, sy: f64) {
        let n = XForm {
            a: sx,
            d: sy,
            ..XForm::default()
        };
        self.mul(&n);
    }

    pub fn apply(&self, x: f64, y: f64) -> (f64, f64) {
        (
            self.a * x + self.c * y + self.e,
            self.b * x + self.d * y + self.f,
        )
    }
}

impl Model {
    fn include_local(
        xf: &XForm,
        x: f64,
        y: f64,
        xmin: &mut f64,
        ymin: &mut f64,
        xmax: &mut f64,
        ymax: &mut f64,
    ) {
        if !is_fin(x) || !is_fin(y) || x.abs() > EXT_LIMIT || y.abs() > EXT_LIMIT {
            return;
        }
        let (dx, dy) = xf.apply(x, y);
        if !is_fin(dx) || !is_fin(dy) || dx.abs() > EXT_LIMIT || dy.abs() > EXT_LIMIT {
            return;
        }
        if dx < *xmin {
            *xmin = dx;
        }
        if dx > *xmax {
            *xmax = dx;
        }
        if dy < *ymin {
            *ymin = dy;
        }
        if dy > *ymax {
            *ymax = dy;
        }
    }

    pub fn block_extents(&mut self, bi: i32, xf: &XForm, depth: i32) {
        if bi < 0 || bi as usize >= self.blocks.len() || depth > 50 {
            return;
        }
        let mut xmin = self.xmin;
        let mut ymin = self.ymin;
        let mut xmax = self.xmax;
        let mut ymax = self.ymax;
        let mut inserts: Vec<(Pt, [f64; 2], f64, i32)> = Vec::new();

        {
            let b = &self.blocks[bi as usize];
            for p in &b.prims {
                if p.kind == KP_TEXT {
                    Self::include_local(xf, p.pos.x, p.pos.y, &mut xmin, &mut ymin, &mut xmax, &mut ymax);
                    Self::include_local(
                        xf,
                        p.pos.x + p.height,
                        p.pos.y,
                        &mut xmin,
                        &mut ymin,
                        &mut xmax,
                        &mut ymax,
                    );
                    Self::include_local(
                        xf,
                        p.pos.x,
                        p.pos.y + p.height,
                        &mut xmin,
                        &mut ymin,
                        &mut xmax,
                        &mut ymax,
                    );
                } else {
                    for q in &p.pts {
                        Self::include_local(xf, q.x, q.y, &mut xmin, &mut ymin, &mut xmax, &mut ymax);
                    }
                }
            }
            for i in &b.inserts {
                inserts.push((i.pos, i.scale, i.rot, i.target));
            }
        }

        self.xmin = xmin;
        self.ymin = ymin;
        self.xmax = xmax;
        self.ymax = ymax;

        for (ipos, iscale, irot, itarget) in inserts {
            if itarget < 0 {
                continue;
            }
            let mut t = XForm::identity();
            t.scale(iscale[0], iscale[1]);
            t.rotate(irot);
            t.translate(ipos.x, ipos.y);
            t.mul(xf);
            self.block_extents(itarget, &t, depth + 1);
        }
    }
}
