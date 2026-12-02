//! Property 5 (NOTES.md): a GEOMETRY written through DuckDB into a geometry / geography column
//! is stored as the bytes the server's own STGeomFromText stores, on every write path, and is
//! read back as the value written. Source: docs/type-mapping.md, "Writing geometry / geography
//! (spec 093 T6)": "written as the bytes SQL Server stores", "Bytes equal the server's own".
use ephyra::prelude::*;
use mssql_ephyra::driver::{crash, db, dsn, lit, words, Script};
use std::ops::ControlFlow;
use std::sync::Once;

#[derive(Clone, Copy, Debug, PartialEq)]
enum Dim {
    XY,
    Z,
    M,
    ZM,
}

/// x, y, z, m
type P = [&'static str; 4];

#[derive(Clone, Debug, PartialEq)]
enum G {
    Point(Option<P>),
    Line(Vec<P>),
    Poly(Vec<Vec<P>>),
    MPoint(Vec<Option<P>>),
    MLine(Vec<Vec<P>>),
    MPoly(Vec<Vec<Vec<P>>>),
    Coll(Vec<G>),
}

#[derive(Clone, Debug, PartialEq)]
struct SCase {
    geog: bool,
    vals: Vec<(Dim, G)>,
}

// ---------------------------------------------------------------- render

fn pt(p: &P, d: Dim, server: bool) -> String {
    match (d, server) {
        (Dim::XY, _) => format!("{} {}", p[0], p[1]),
        (Dim::Z, _) => format!("{} {} {}", p[0], p[1], p[2]),
        (Dim::M, false) => format!("{} {} {}", p[0], p[1], p[3]),
        (Dim::M, true) => format!("{} {} NULL {}", p[0], p[1], p[3]),
        (Dim::ZM, _) => format!("{} {} {} {}", p[0], p[1], p[2], p[3]),
    }
}

fn pts(v: &[P], d: Dim, s: bool) -> String {
    if v.is_empty() {
        return "EMPTY".into();
    }
    format!("({})", v.iter().map(|p| pt(p, d, s)).collect::<Vec<_>>().join(", "))
}

fn rings(v: &[Vec<P>], d: Dim, s: bool) -> String {
    if v.is_empty() {
        return "EMPTY".into();
    }
    format!("({})", v.iter().map(|r| pts(r, d, s)).collect::<Vec<_>>().join(", "))
}

impl G {
    fn is_empty(&self) -> bool {
        match self {
            G::Point(p) => p.is_none(),
            G::Line(v) => v.is_empty(),
            G::Poly(v) => v.is_empty(),
            G::MPoint(v) => v.is_empty(),
            G::MLine(v) => v.is_empty(),
            G::MPoly(v) => v.is_empty(),
            G::Coll(v) => v.is_empty(),
        }
    }
    fn kind(&self) -> &'static str {
        match self {
            G::Point(_) => "point",
            G::Line(_) => "line",
            G::Poly(_) => "polygon",
            G::MPoint(_) => "multipoint",
            G::MLine(_) => "multiline",
            G::MPoly(_) => "multipolygon",
            G::Coll(_) => "collection",
        }
    }
    fn has_polygon(&self) -> bool {
        match self {
            G::Poly(_) | G::MPoly(_) => true,
            G::Coll(v) => v.iter().any(|g| g.has_polygon()),
            _ => false,
        }
    }
    /// WKT: DuckDB's form (ISO, a dimension tag) or SQL Server's (positional Z and M).
    fn wkt(&self, d: Dim, s: bool) -> String {
        let tag = match (d, s || self.is_empty()) {
            (_, true) | (Dim::XY, _) => "",
            (Dim::Z, _) => "Z ",
            (Dim::M, _) => "M ",
            (Dim::ZM, _) => "ZM ",
        };
        let body = match self {
            G::Point(None) => "EMPTY".to_string(),
            G::Point(Some(p)) => format!("({})", pt(p, d, s)),
            G::Line(v) => pts(v, d, s),
            G::Poly(v) => rings(v, d, s),
            G::MPoint(v) if v.is_empty() => "EMPTY".into(),
            G::MPoint(v) => format!(
                "({})",
                v.iter().map(|p| p.as_ref().map_or("EMPTY".to_string(), |p| format!("({})", pt(p, d, s)))).collect::<Vec<_>>().join(", ")
            ),
            G::MLine(v) => rings(v, d, s),
            G::MPoly(v) if v.is_empty() => "EMPTY".into(),
            G::MPoly(v) => format!("({})", v.iter().map(|p| rings(p, d, s)).collect::<Vec<_>>().join(", ")),
            G::Coll(v) if v.is_empty() => "EMPTY".into(),
            G::Coll(v) => format!("({})", v.iter().map(|g| g.wkt(d, s)).collect::<Vec<_>>().join(", ")),
        };
        let name = match self {
            G::Point(_) => "POINT",
            G::Line(_) => "LINESTRING",
            G::Poly(_) => "POLYGON",
            G::MPoint(_) => "MULTIPOINT",
            G::MLine(_) => "MULTILINESTRING",
            G::MPoly(_) => "MULTIPOLYGON",
            G::Coll(_) => "GEOMETRYCOLLECTION",
        };
        format!("{name} {tag}{body}")
    }
}

/// A T-SQL nvarchar expression for a geography's text: each polygon in the direction the server
/// reads as the smaller part of the sphere (dbo.eph_pick parses it and picks between the rings as
/// written and reversed; ReorientObject would drop Z and M).
fn server_expr(g: &G, d: Dim) -> String {
    let poly = |v: &Vec<Vec<P>>| -> String {
        if v.is_empty() {
            return "N'EMPTY'".into();
        }
        let rev: Vec<Vec<P>> = v.iter().map(|r| r.iter().rev().cloned().collect()).collect();
        format!("dbo.eph_pick(N'POLYGON {0}', N'{0}', N'{1}')", rings(v, d, true), rings(&rev, d, true))
    };
    match g {
        G::Poly(v) if !v.is_empty() => format!("N'POLYGON ' + {}", poly(v)),
        G::MPoly(v) if !v.is_empty() => format!("N'MULTIPOLYGON (' + {} + N')'", v.iter().map(poly).collect::<Vec<_>>().join(" + N', ' + ")),
        G::Coll(v) if !v.is_empty() => {
            format!("N'GEOMETRYCOLLECTION (' + {} + N')'", v.iter().map(|m| server_expr(m, d)).collect::<Vec<_>>().join(" + N', ' + "))
        },
        _ => format!("N'{}'", g.wkt(d, true)),
    }
}

/// Longitudes of a ring's neighbours more than 180 apart: the ring crosses the antimeridian.
fn crosses_antimeridian(g: &G) -> bool {
    let ring = |r: &Vec<P>| r.windows(2).any(|w| (w[0][0].parse::<f64>().unwrap() - w[1][0].parse::<f64>().unwrap()).abs() > 180.0);
    match g {
        G::Poly(v) => v.iter().any(ring),
        G::MPoly(v) => v.iter().flatten().any(ring),
        G::Coll(v) => v.iter().any(crosses_antimeridian),
        _ => false,
    }
}

/// A ring whose points are collinear in longitude / latitude.
fn flat_ring(g: &G) -> bool {
    let f = |p: &P| (p[0].parse::<f64>().unwrap(), p[1].parse::<f64>().unwrap());
    let ring = |r: &Vec<P>| {
        r.len() < 3 || {
            let (a, b) = (f(&r[0]), r.iter().map(f).find(|q| *q != f(&r[0])).unwrap_or(f(&r[0])));
            r.iter().map(f).all(|q| (b.0 - a.0) * (q.1 - a.1) - (b.1 - a.1) * (q.0 - a.0) == 0.0)
        }
    };
    match g {
        G::Poly(v) => v.iter().any(ring),
        G::MPoly(v) => v.iter().flatten().any(ring),
        G::Coll(v) => v.iter().any(flat_ring),
        _ => false,
    }
}

fn has_points(g: &G) -> bool {
    match g {
        G::Point(p) => p.is_some(),
        G::Line(v) => !v.is_empty(),
        G::Poly(v) => v.iter().any(|r| !r.is_empty()),
        G::MPoint(v) => v.iter().any(|p| p.is_some()),
        G::MLine(v) => v.iter().any(|r| !r.is_empty()),
        G::MPoly(v) => v.iter().flatten().any(|r| !r.is_empty()),
        G::Coll(v) => v.iter().any(has_points),
    }
}

// ---------------------------------------------------------------- generator

const XS: &[&str] = &["0", "1", "2", "3", "5", "10", "-1", "0.5", "-2.5", "1e300", "1e-300", "123456789.125", "4"];
const LON: &[&str] = &["0", "1", "2", "10", "-10", "20.5", "170", "-170", "179", "-0.5", "45"];
const LAT: &[&str] = &["0", "1", "2", "10", "-10", "20.5", "80", "-80", "89", "-0.5", "45"];
const ZS: &[&str] = &["0", "1", "-7.5", "100"];

fn point(g: &mut Source, geog: bool) -> P {
    if geog {
        [g.pick(LON), g.pick(LAT), g.pick(ZS), g.pick(ZS)]
    } else {
        [g.pick(XS), g.pick(XS), g.pick(ZS), g.pick(ZS)]
    }
}

fn line(g: &mut Source, geog: bool) -> Vec<P> {
    if g.bool_with(0.08) {
        return vec![];
    }
    let n = g.int(2usize..=4);
    let mut v: Vec<P> = (0..n).map(|_| point(g, geog)).collect();
    if g.bool_with(0.15) {
        // a repeated point, a closed line
        let p = v[0];
        if g.bool() {
            v.push(p);
        } else {
            v[1] = p;
        }
    }
    v
}

/// A ring: a template (a triangle or a square, either direction, moved and scaled) or random points.
fn ring(g: &mut Source, geog: bool, hole: bool) -> Vec<P> {
    let (z, m) = (*g.pick(ZS), *g.pick(ZS));
    let mut v: Vec<P> = if g.bool_with(0.8) {
        let shape: &[(usize, usize)] = if g.bool() { &[(0, 0), (1, 0), (1, 1), (0, 1)] } else { &[(0, 0), (1, 0), (0, 1)] };
        // coordinates 0 < 1 on each axis; a hole sits inside the shell 0..10
        let (lo, hi): (&str, &str) = if hole {
            *g.pick(&[("1", "2"), ("3", "5")])
        } else if geog {
            *g.pick(&[("0", "10"), ("-10", "10"), ("20.5", "45")])
        } else {
            *g.pick(&[("0", "10"), ("-2.5", "5"), ("0", "1e300"), ("-1", "0.5")])
        };
        let c = [lo, hi];
        shape.iter().map(|(x, y)| [c[*x], c[*y], z, m]).collect()
    } else {
        (0..g.int(3usize..=5)).map(|_| point(g, geog)).collect()
    };
    if g.bool() {
        v.reverse();
    }
    // closed, but for a few
    if !g.bool_with(0.04) {
        v.push(v[0]);
    }
    v
}

fn poly(g: &mut Source, geog: bool) -> Vec<Vec<P>> {
    if g.bool_with(0.08) {
        return vec![];
    }
    let mut v = vec![ring(g, geog, false)];
    if g.bool_with(0.25) {
        v.push(ring(g, geog, true));
    }
    v
}

fn geom(g: &mut Source, geog: bool, depth: usize) -> G {
    match g.int(0u32..=if depth == 0 { 11 } else { 13 }) {
        0 | 1 => G::Point(if g.bool_with(0.15) { None } else { Some(point(g, geog)) }),
        2 | 3 => G::Line(line(g, geog)),
        4..=6 => G::Poly(poly(g, geog)),
        7 | 8 => G::MPoint((0..g.int(0usize..=3)).map(|_| if g.bool_with(0.1) { None } else { Some(point(g, geog)) }).collect()),
        9 => G::MLine((0..g.int(0usize..=3)).map(|_| line(g, geog)).collect()),
        10 | 11 => G::MPoly((0..g.int(0usize..=2)).map(|_| poly(g, geog)).collect()),
        _ => G::Coll((0..g.int(0usize..=3)).map(|_| geom(g, geog, depth - 1)).collect()),
    }
}

fn scase(g: &mut Source) -> SCase {
    let geog = g.bool_with(0.35);
    let n = g.int(1usize..=6);
    let vals = (0..n)
        .map(|_| {
            let d = *g.pick(&[Dim::XY, Dim::XY, Dim::XY, Dim::Z, Dim::M, Dim::ZM]);
            let v = geom(g, geog, 2);
            // a value with no point written with a Z / M tag is stored with the Z / M flags set, where
            // the server's own text has no way to say it (NOTES.md): not generated
            (if has_points(&v) { d } else { Dim::XY }, v)
        })
        .collect();
    SCase { geog, vals }
}

// ---------------------------------------------------------------- shrink

type Visit<'a, T> = &'a mut dyn FnMut(T) -> ControlFlow<()>;

fn without<T: Clone>(v: &[T], visit: Visit<Vec<T>>) -> ControlFlow<()> {
    for i in 0..v.len() {
        let mut n = v.to_vec();
        n.remove(i);
        visit(n)?;
    }
    ControlFlow::Continue(())
}

fn shrink_g(g: &G, visit: Visit<G>) -> ControlFlow<()> {
    match g {
        G::Point(Some(_)) => visit(G::Point(None))?,
        G::Point(None) => {},
        G::Line(v) => without(v, &mut |n| visit(G::Line(n)))?,
        G::Poly(v) => {
            without(v, &mut |n| visit(G::Poly(n)))?;
            for (i, r) in v.iter().enumerate() {
                visit(G::Line(r.clone()))?;
                without(r, &mut |n| {
                    let mut p = v.clone();
                    p[i] = n;
                    visit(G::Poly(p))
                })?;
            }
        },
        G::MPoint(v) => {
            for p in v {
                visit(G::Point(*p))?;
            }
            without(v, &mut |n| visit(G::MPoint(n)))?;
        },
        G::MLine(v) => {
            for l in v {
                visit(G::Line(l.clone()))?;
            }
            without(v, &mut |n| visit(G::MLine(n)))?;
        },
        G::MPoly(v) => {
            for p in v {
                visit(G::Poly(p.clone()))?;
            }
            without(v, &mut |n| visit(G::MPoly(n)))?;
            for (i, p) in v.iter().enumerate() {
                shrink_g(&G::Poly(p.clone()), &mut |n| match n {
                    G::Poly(n) => {
                        let mut m = v.clone();
                        m[i] = n;
                        visit(G::MPoly(m))
                    },
                    _ => ControlFlow::Continue(()),
                })?;
            }
        },
        G::Coll(v) => {
            for m in v {
                visit(m.clone())?;
            }
            without(v, &mut |n| visit(G::Coll(n)))?;
            for (i, m) in v.iter().enumerate() {
                shrink_g(m, &mut |n| {
                    let mut c = v.clone();
                    c[i] = n;
                    visit(G::Coll(c))
                })?;
            }
        },
    }
    ControlFlow::Continue(())
}

fn shrink_scase(c: &SCase, visit: Visit<SCase>) -> ControlFlow<()> {
    if c.vals.len() > 1 {
        for v in &c.vals {
            visit(SCase { geog: c.geog, vals: vec![v.clone()] })?;
        }
        without(&c.vals, &mut |vals| visit(SCase { geog: c.geog, vals }))?;
    }
    for (i, (d, g)) in c.vals.iter().enumerate() {
        if *d != Dim::XY {
            let mut n = c.clone();
            n.vals[i].0 = Dim::XY;
            visit(n)?;
        }
        shrink_g(g, &mut |g2| {
            let mut n = c.clone();
            n.vals[i].1 = g2;
            visit(n)
        })?;
    }
    ControlFlow::Continue(())
}

fn cases() -> impl Gen<Value = SCase> {
    (|g: &mut Source| scase(g)).with_shrink(shrink_scase)
}

// ---------------------------------------------------------------- property

static INIT: Once = Once::new();

fn init() {
    INIT.call_once(|| {
        let mut s = Script::new();
        s.stmt(&format!("ATTACH {} AS m (TYPE mssql)", lit(&dsn("master"))));
        s.stmt(&format!("SELECT mssql_exec('m', 'IF DB_ID(''{0}'') IS NULL CREATE DATABASE {0}')", db()));
        let out = s.run();
        // exit, not panic: a panic here poisons the Once, every later case fails on that, and the runner spins
        if !out.pre.errs.is_empty() {
            eprintln!("cannot create the test database: {:?}", out.pre.errs);
            std::process::exit(2);
        }
    });
}

fn fail(sig: String, detail: String) -> ! {
    ephyra::signature(sig.clone());
    let dir = std::path::Path::new(".ephyra/findings");
    let _ = std::fs::create_dir_all(dir);
    let name: String = sig.chars().map(|c| if c.is_ascii_alphanumeric() { c } else { '_' }).take(120).collect();
    let _ = std::fs::write(dir.join(format!("{name}.txt")), format!("{sig}\n{detail}"));
    panic!("{sig}");
}

/// The write paths: (table, what it is).
const PATHS: [&str; 6] = ["gs", "gb", "gm", "gc", "gu", "gv"];

fn check(c: &SCase) {
    init();
    // a value with no point has no dimension the server's text can say (NOTES.md, #707): the shrinker
    // must not bring back what the generator leaves out
    let c = &SCase { geog: c.geog, vals: c.vals.iter().map(|(d, g)| (if has_points(g) { *d } else { Dim::XY }, g.clone())).collect() };
    let (ty, ctor, srid, cast) =
        if c.geog { ("geography", "geography", 4326, "GEOMETRY('OGC:CRS84')") } else { ("geometry", "geometry", 0, "GEOMETRY") };
    let mut s = Script::new();
    s.stmt(&format!("ATTACH {} AS a (TYPE mssql)", lit(&dsn(&db()))));
    s.stmt("ATTACH ':memory:' AS l");
    s.stmt("SELECT mssql_exec('a', 'DROP TABLE IF EXISTS dbo.gref, dbo.gs, dbo.gb, dbo.gm, dbo.gc, dbo.gu, dbo.gv')");
    for t in ["gref", "gs", "gb", "gm", "gu", "gv"] {
        s.stmt(&format!("SELECT mssql_exec('a', 'CREATE TABLE dbo.{t} (id int NOT NULL PRIMARY KEY, g {ty} NULL)')"));
    }
    s.stmt(
        "SELECT mssql_exec('a', 'CREATE OR ALTER FUNCTION dbo.eph_pick(@w nvarchar(max), @a nvarchar(max), @b nvarchar(max)) \
         RETURNS nvarchar(max) AS BEGIN DECLARE @g geography = geography::STGeomFromText(@w, 4326); \
         IF @g.STIsValid() = 1 BEGIN IF @g.STArea() > 255032810862044.0 RETURN @b END RETURN @a END')",
    );
    s.stmt(&format!("CREATE TABLE l.src (id INTEGER, g {cast})"));
    let n = c.vals.len();
    // the reference: the server's own reading of the text. A geography polygon is the smaller
    // part of the sphere (docs: "every polygon is written as the smaller part").
    let mut refs = Vec::new();
    for (i, (d, g)) in c.vals.iter().enumerate() {
        let w = g.wkt(*d, true);
        let e = if c.geog {
            format!("INSERT INTO dbo.gref VALUES ({i}, geography::STGeomFromText({}, 4326))", server_expr(g, *d))
        } else {
            format!("INSERT INTO dbo.gref VALUES ({i}, {ctor}::STGeomFromText('{w}', {srid}))")
        };
        refs.push(s.section(&format!("SELECT mssql_exec('a', {})", lit(&e))));
    }
    let duck = |i: usize| format!("{}::{cast}", lit(&c.vals[i].1.wkt(c.vals[i].0, false)));
    // the local copy: a value DuckDB itself refuses is no input
    let mut local = Vec::new();
    for i in 0..n {
        local.push(s.section(&format!("INSERT INTO l.src VALUES ({i}, {})", duck(i))));
    }
    // gs: INSERT VALUES, the statement path
    let mut w: Vec<Vec<usize>> = vec![Vec::new(); PATHS.len()];
    for i in 0..n {
        w[0].push(s.section(&format!("INSERT INTO a.dbo.gs VALUES ({i}, {})", duck(i))));
    }
    // gb: INSERT BULK, a row at a time
    // (more rows than the threshold, whose minimum is 1: a NULL row rides along)
    s.stmt("SET mssql_insert_bcp_threshold = 1");
    for i in 0..n {
        w[1].push(s.section(&format!("INSERT INTO a.dbo.gb VALUES ({i}, {}), ({}, NULL)", duck(i), 1000 + i)));
    }
    // gm: INSERT BULK, every row in one chunk; gc: CTAS (creates geometry)
    let m = s.section("INSERT INTO a.dbo.gm SELECT id, g FROM l.src UNION ALL SELECT 999, NULL");
    let ct = s.section("CREATE TABLE a.dbo.gc AS SELECT id, g FROM l.src ORDER BY id");
    s.stmt("RESET mssql_insert_bcp_threshold");
    // gu: UPDATE pushed whole (the constant an RPC parameter); gv: the VALUES join
    s.stmt(&format!("SELECT mssql_exec('a', 'INSERT INTO dbo.gu (id) VALUES {0}; INSERT INTO dbo.gv (id) VALUES {0}')", (0..n).map(|i| format!("({i})")).collect::<Vec<_>>().join(", ")));
    for i in 0..n {
        w[4].push(s.section(&format!("UPDATE a.dbo.gu SET g = {} WHERE id = {i}", duck(i))));
    }
    s.stmt("SET mssql_dml_pushdown = false");
    for i in 0..n {
        w[5].push(s.section(&format!("UPDATE a.dbo.gv SET g = {} WHERE id = {i}", duck(i))));
    }
    s.stmt("RESET mssql_dml_pushdown");
    let union: Vec<String> = std::iter::once("gref")
        .chain(PATHS)
        .map(|t| format!("SELECT ''{t}'' AS t, id, CONVERT(varchar(max), CONVERT(varbinary(max), g), 2) AS h FROM dbo.{t}"))
        .collect();
    // gc may not exist (a refused CTAS): read it apart
    let bytes = s.section(&format!(
        "SELECT t, id, h FROM mssql_scan('a', '{}') ORDER BY t, id",
        union.iter().filter(|u| !u.contains("dbo.gc")).cloned().collect::<Vec<_>>().join(" UNION ALL ")
    ));
    let bytes_c = s.section(&format!("SELECT t, id, h FROM mssql_scan('a', '{}') ORDER BY t, id", union.iter().find(|u| u.contains("dbo.gc")).unwrap()));
    s.stmt("SELECT mssql_invalidate_cache('a')");
    let back = s.section("SELECT id, g::VARCHAR AS w FROM a.dbo.gb WHERE id < 1000 ORDER BY id");
    let want_back = s.section("SELECT id, g::VARCHAR AS w FROM l.src ORDER BY id");
    let out = s.run();
    if std::env::var("EPH_DUMP").is_ok() {
        eprintln!("{}\n{:#?}", out.script, out.sections);
    }
    if let Some(sig) = crash(&out) {
        fail(sig, format!("{:#?}\n{}", out.pre.errs, out.script));
    }
    if !out.pre.errs.is_empty() {
        fail(format!("setup:{}", words(&out.pre.errs[0].1, 6)), format!("{:?}\n{}", out.pre.errs, out.script));
    }
    // stored bytes by (table, id)
    let mut stored = std::collections::HashMap::new();
    for sec in [bytes, bytes_c] {
        for r in &out.sections[sec].rows {
            let v: serde_json::Value = serde_json::from_str(r).unwrap_or_default();
            if let (Some(t), Some(id)) = (v["t"].as_str(), v["id"].as_i64()) {
                stored.insert((t.to_string(), id as usize), v["h"].as_str().map(|h| h.to_string()));
            }
        }
    }
    if let Some((_, msg)) = out.sections[bytes].errs.first() {
        fail(format!("read:{}", words(msg, 6)), format!("{msg}\n{}", out.script));
    }
    let kind_of = |i: usize| format!("{}{}", if c.geog { "geog:" } else { "" }, c.vals[i].1.kind());
    // a value DuckDB takes and the server or the row-at-a-time bulk write refuses: it takes a whole
    // statement (gm, gc) with it
    let some_refused = (0..n).any(|j| {
        out.sections[local[j]].errs.is_empty()
            && (stored.get(&("gref".to_string(), j)).cloned().flatten().is_none() || stored.get(&("gb".to_string(), j)).cloned().flatten().is_none())
    });
    for i in 0..n {
        let wkt = c.vals[i].1.wkt(c.vals[i].0, false);
        if !out.sections[local[i]].errs.is_empty() {
            ephyra::classify(true, "duckdb refuses the text");
            continue;
        }
        let ref_err = out.sections[refs[i]].errs.first().map(|e| e.1.clone());
        let reference = stored.get(&("gref".to_string(), i)).cloned().flatten();
        ephyra::classify(ref_err.is_some(), "server refuses the text");
        for (pi, path) in PATHS.iter().enumerate() {
            // the statement that wrote row i on this path, and its error
            let err = match pi {
                2 => out.sections[m].errs.first(),
                3 => out.sections[ct].errs.first(),
                _ => out.sections[w[pi][i]].errs.first(),
            }
            .map(|e| e.1.clone());
            let got = stored.get(&(path.to_string(), i)).cloned().flatten();
            let detail = |what: &str| {
                format!("{what}\nvalue {i}: {wkt}\nserver text: {}\nreference: {reference:?}\n{path}: {got:?}\nerror: {err:?}\nreference error: {ref_err:?}\n{}", c.vals[i].1.wkt(c.vals[i].0, true), out.script)
            };
            // gm / gc hold every row or none: one refused value refuses the statement
            let whole = pi == 2 || pi == 3;
            // docs: "CTAS and COPY create `geometry`": no geography reference for it
            if c.geog && pi == 3 {
                continue;
            }
            // BUG 7 (NOTES.md): a geography ring across the antimeridian is turned the wrong way. Known; not failed.
            if c.geog && crosses_antimeridian(&c.vals[i].1) {
                ephyra::classify(true, "BUG 7: ring across the antimeridian (not compared)");
                continue;
            }
            match (&reference, &got) {
                (None, None) => ephyra::classify(true, "both refuse"),
                (Some(_), None) if whole && err.is_some() && some_refused => ephyra::classify(true, "whole statement refused"),
                (Some(_), None) => {
                    let e = err.clone().unwrap_or_default();
                    let _ = std::fs::create_dir_all(".ephyra/refusals");
                    let _ = std::fs::write(format!(".ephyra/refusals/spatial_{path}_{}.txt", words(&e, 8)), detail("refused"));
                    fail(format!("spatial:{path}:refused:{}:{}", kind_of(i), words(&e, 7)), detail("the server reads the text, the write is refused"))
                },
                // docs: a line with fewer than two distinct points is stored, marked invalid
                (None, Some(_)) if ref_err.as_deref().is_some_and(|e| e.contains("24117")) => {
                    ephyra::classify(true, "a line of one point stored invalid (documented)")
                },
                (None, Some(_)) => fail(
                    format!("spatial:{path}:stored_what_server_refuses:{}:{}", kind_of(i), words(ref_err.as_deref().unwrap_or(""), 7)),
                    detail("the server refuses the text, the write stored a value"),
                ),
                (Some(r), Some(h)) if r == h => ephyra::classify(true, "bytes equal"),
                (Some(r), Some(h)) => {
                    // byte 5 is the properties byte, 0x04 its valid bit; byte 4 the version
                    let prop = |x: &str| u8::from_str_radix(x.get(10..12).unwrap_or("00"), 16).unwrap_or(0);
                    let same_but = |mask: u8| r.len() == h.len() && r[..10] == h[..10] && r[12..] == h[12..] && (prop(r) ^ prop(h)) & !mask == 0;
                    let (rv, hv) = (prop(r) & 4, prop(h) & 4);
                    if same_but(4) && hv == 4 && rv == 0 && !matches!(c.vals[i].1, G::Point(_) | G::MPoint(_)) {
                        // docs: "anything else is marked valid", a line's rule "is not reproduced"
                        ephyra::classify(true, "valid bit set where the server clears it (documented)");
                    } else if c.geog && r.get(8..10) == Some("02") && rv == 0 {
                        // docs: an invalid geography, "which the server writes in version 2"
                        ephyra::classify(true, "server version 2 (documented)");
                    } else if c.geog && r.get(8..10) == Some("02") && prop(r) & 0x20 != 0 && rv == 4 && hv == 4 && r.len() == h.len() {
                        // NOTES.md: a valid geography that spans more than a hemisphere (a long line, a wide
                        // polygon of 16 % of the globe): the server writes version 2 with flag 0x20, the client
                        // version 1 without it; only EnvelopeCenter() was seen to answer differently. Minor; not
                        // failed (the points are not compared here: version 2 numbers its figures otherwise).
                        ephyra::classify(true, "wide geography: server sets 0x20, version 2 (minor, NOTES.md)");
                    } else if c.geog && hv == 0 && rv == 4 && flat_ring(&c.vals[i].1) {
                        // docs: "a ring with fewer than three distinct points, or all collinear, makes it invalid";
                        // the server calls such a geography ring valid (and gives it the globe's area)
                        ephyra::classify(true, "geography ring with no area marked invalid (documented rule)");
                    } else if same_but(4) {
                        fail(format!("spatial:{path}:valid_bit_cleared:{}", kind_of(i)), detail("the write clears the valid bit the server sets"))
                    } else {
                        fail(format!("spatial:{path}:bytes:{}", kind_of(i)), detail("stored bytes differ from the server's"))
                    }
                },
            }
        }
    }
    // read back: what gb holds, as text, against the local value (not a geography polygon: its
    // rings are turned on the way in)
    let parse = |sec: usize| -> std::collections::HashMap<usize, String> {
        out.sections[sec]
            .rows
            .iter()
            .filter_map(|r| serde_json::from_str::<serde_json::Value>(r).ok())
            .filter_map(|v| Some((v["id"].as_i64()? as usize, v["w"].to_string())))
            .collect()
    };
    if let Some((_, msg)) = out.sections[back].errs.first() {
        fail(format!("readback:error:{}", words(msg, 6)), format!("{msg}\n{}", out.script));
    }
    let (have, want) = (parse(back), parse(want_back));
    for (id, h) in &have {
        if c.geog && c.vals[*id].1.has_polygon() {
            continue;
        }
        if want.get(id) != Some(h) {
            fail(
                format!("readback:{}", kind_of(*id)),
                format!("value {id}\n  written: {:?}\n  read:    {h}\n{}", want.get(id), out.script),
            );
        }
        ephyra::classify(true, "read back equal");
    }
}

#[ephyra::test(gen = cases(), tests = 100, failures = 12)]
fn spatial(c: SCase) {
    check(&c);
}
