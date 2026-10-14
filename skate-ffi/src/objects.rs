//! The object dropper's objects, made by Setup's skate-objects.exe from the
//! player's Skate 3: `objects.txt` (their order is the kind number the host
//! uses), `collision.rwcm` (every object's retail ClusteredMesh, with Skate's
//! own edge data) and `rails.txt` (Skate's own splines), all in Skate space:
//! Y up, metres.
//!
//! Placed objects join every world build: their triangles keep Skate's edge
//! codes and surfaces. (2026-10-08 tried leaving out undersides and faces
//! past rail ends, with the edge codes worked out again: offline grinds
//! looked better, in game the board bailed on them constantly. Reverted
//! 2026-10-09: keep Skate's own collision as it is.) Their grind rails are found with the host's world
//! (the rail finder sees the ground around them, so the edges they stand on
//! aren't rails), except for objects flagged "splines" in objects.txt (the
//! finder sees nothing on them): those grind on Skate's own splines.
//! SK_OBJECT_RAILS=found or =splines makes every object use one, for tests.
use bevy::math::{Mat4, Vec3};
use skate_data::retail_collision::{RetailTriangle, visit_clusters};
use skate_host::bridge::NativeTriangle;
use std::collections::HashMap;
use std::path::Path;

use crate::{from_skate, to_skate};

/// One placed object for `sk_objects_set`. `transform` (host space,
/// column-major, rotation and translation only) moves the object's model,
/// taken in host axes and units (Skate's model axes and metres through the
/// same mapping as everything else: x, -z, y), into the host's world.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct SkObject {
    pub kind: u32,
    pub transform: [f32; 16],
}
const _: () = assert!(size_of::<SkObject>() == 68);

/// SK_OBJECT_RAILS: Some(true) every object on its splines, Some(false)
/// every object through the rail finder, None each as objects.txt says.
fn forced_splines() -> Option<bool> {
    match std::env::var("SK_OBJECT_RAILS").ok()?.to_ascii_lowercase().as_str() {
        "splines" => Some(true),
        "found" => Some(false),
        _ => None,
    }
}

pub struct Kind {
    pub name: String,
    pub triangles: Vec<RetailTriangle>,
    pub splines: Vec<Vec<Vec3>>,
    pub own_splines: bool, // grinds on its splines (objects.txt flag "splines")
}

/// SanAnskateas addition (2026-10-09): kinds grinding on Skate's own splines
/// although objects.txt doesn't flag them (no Setup re-run needed), because
/// the rail finder's lines were wrong next to Skate's. Manual pad + rail: the
/// rail as its two top corners (5 cm off centre, 2 cm under the top) plus a
/// pad edge 13-23 cm beside it that Skate leaves out, so a board coming down
/// on the rail was grabbed by the wrong line (in game: grinding 14 cm under
/// the rail top, or on the pad edge with the rail against the trucks). Park
/// bench: every seat edge doubled 6 cm lower (the slab's bottom corner),
/// so the trucks met edges and corners badly.
const SKATE_LINES: [&str; 2] = ["bu_DMO_Glbl_manualPadrail1", "aq_DMO_glbl_PJBench"];

/// The objects the converter made, in `objects.txt` order.
pub struct Library {
    pub kinds: Vec<Kind>,
}

impl Library {
    pub fn load(dir: &Path) -> Result<Self, String> {
        let read = |name: &str| {
            let path = dir.join(name);
            std::fs::read(&path).map_err(|e| format!("{}: {e}", path.display()))
        };
        let list = String::from_utf8_lossy(&read("objects.txt")?).into_owned();
        let mut collision: HashMap<String, Vec<RetailTriangle>> = HashMap::new();
        visit_clusters(&read("collision.rwcm")?, |name, triangles| {
            collision.entry(name.to_string()).or_default().extend_from_slice(triangles);
            Ok(())
        })?;
        let mut splines: HashMap<String, Vec<Vec<Vec3>>> = HashMap::new();
        for line in String::from_utf8_lossy(&read("rails.txt")?).lines().filter(|l| !l.starts_with('#')) {
            let Some((name, points)) = line.split_once('\t') else { continue };
            let rail: Option<Vec<Vec3>> = points
                .split(' ')
                .map(|p| {
                    let v: Vec<f32> = p.split(',').filter_map(|x| x.parse().ok()).collect();
                    (v.len() == 3 && v.iter().all(|x| x.is_finite())).then(|| Vec3::new(v[0], v[1], v[2]))
                })
                .collect();
            match rail {
                Some(rail) if rail.len() >= 2 => splines.entry(name.to_string()).or_default().push(rail),
                _ => return Err(format!("bad rails.txt line for {name}")),
            }
        }
        let mut kinds = Vec::new();
        for line in list.lines().filter(|l| !l.trim().is_empty() && !l.starts_with('#')) {
            let columns: Vec<&str> = line.split('\t').collect();
            let name = *columns.get(1).ok_or_else(|| format!("bad objects.txt line: {line}"))?;
            let flags = columns.get(3).copied().unwrap_or("-");
            let triangles = collision.remove(name).ok_or_else(|| format!("{name} has no collision"))?;
            if triangles.iter().any(|t| t.edges.is_none()) {
                return Err(format!("{name}: collision without Skate's edge data"));
            }
            kinds.push(Kind {
                name: name.to_string(),
                triangles,
                splines: splines.remove(name).unwrap_or_default(),
                own_splines: flags.split(',').any(|f| f == "splines") || SKATE_LINES.contains(&name),
            });
        }
        if kinds.is_empty() {
            return Err("objects.txt lists no objects".into());
        }
        Ok(Self { kinds })
    }
}

/// One placed object, ready for world builds.
pub struct One {
    pub native: Vec<NativeTriangle>, // Skate space
    pub host: Vec<[Vec3; 3]>,        // the same triangles in host space, for the rail finder
    pub splines: Vec<Vec<[f32; 3]>>, // Skate space
    pub own_splines: bool,           // see `Kind`
    pub lo: Vec3,                    // host-space bounds
    pub hi: Vec3,
}

/// The placed objects (`sk_objects_set`).
#[derive(Default)]
pub struct Placed {
    pub objects: Vec<One>,
}

/// What a world build takes from the placed objects in its area.
#[derive(Default)]
pub struct Near {
    pub native: Vec<NativeTriangle>,
    pub host: Vec<[Vec3; 3]>,
    pub splines: Vec<Vec<[f32; 3]>>,
}

/// SanAnskateas addition: parts of a kind the board's collision leaves out
/// (GTA's collision for CJ and cars keeps them; Skate's edge codes of the
/// rest stay as they are). `model` is the triangle in model space, host
/// axes, metres.
///
/// The fancy rail's bar (3.3 cm thick) ends in a hook curling down, with a
/// brace from the hook back to the post. Skate collides with a triangle as a
/// slab behind its face, so the hook's and brace's faces turned back at a
/// board leaving the bar stood up through its end: a 2026-10-08 contact trace
/// had the front truck and deck hitting the hook's underside and the brace
/// 10-25 cm above them, and grinds stopped dead at the end (or threw the
/// skater off). Everything wholly past the posts' outer faces (y 0.048 and
/// -4.547) that reaches above 10 cm goes; the floor plates stay.
fn board_ignores(kind: &str, model: &[Vec3; 3]) -> bool {
    match kind {
        "ba_DMO_Glbl_RailFancyMedFlatMed" => {
            let past = model.iter().all(|p| p.y >= 0.047) || model.iter().all(|p| p.y <= -4.546);
            let post_face = model.iter().all(|p| (p.y - 0.048).abs() < 0.002) || model.iter().all(|p| (p.y + 4.547).abs() < 0.002);
            past && !post_face && model.iter().any(|p| p.z > 0.1)
        }
        // The medium wedge's lip has side wings; the one at y < 0 ends in a
        // near-vertical face turned back up the ramp (triangle 104, x -0.50
        // to -0.32), standing 7 cm over the street beside the ramp. Rolling
        // down near that side, the outer wheel hit it and stopped the board
        // dead at the bottom (2026-10-09 contact trace: left front wheel,
        // front truck and deck, normals -0.8..-0.9 along x). The other wing's
        // back is sloped and stays.
        "bs_DMO_glbl_WedgeRampMedium" => {
            let n = (model[1] - model[0]).cross(model[2] - model[0]).normalize_or_zero();
            n.x < -0.8 && n.z.abs() < 0.2 && model.iter().all(|p| p.y <= 0.001 && (-0.51..=-0.31).contains(&p.x))
        }
        _ => false,
    }
}

impl Placed {
    pub fn new(library: &Library, objects: &[SkObject], meters_per_unit: f32) -> Result<Self, String> {
        let mut placed = Placed::default();
        for (i, o) in objects.iter().enumerate() {
            let kind = library.kinds.get(o.kind as usize).ok_or_else(|| format!("object {i}: no kind {}", o.kind))?;
            let m = Mat4::from_cols_array(&o.transform);
            // Rotation and translation only: a mirror would turn the
            // triangles inside out, a scale would break Skate's edge data.
            let axes = [m.x_axis.truncate(), m.y_axis.truncate(), m.z_axis.truncate()];
            let rigid = m.is_finite()
                && axes.iter().all(|a| (a.length() - 1.).abs() < 1e-3)
                && (m.determinant() - 1.).abs() < 1e-2
                && m.row(3).abs_diff_eq(bevy::math::Vec4::W, 1e-5);
            if !rigid {
                return Err(format!("object {i}: transform must be a rotation and a translation"));
            }
            let place = |p: Vec3| m.transform_point3(from_skate(p, meters_per_unit));
            let mut one = One {
                native: Vec::with_capacity(kind.triangles.len()),
                host: Vec::with_capacity(kind.triangles.len()),
                splines: Vec::new(),
                own_splines: kind.own_splines,
                lo: Vec3::splat(f32::MAX),
                hi: Vec3::splat(f32::MIN),
            };
            for t in &kind.triangles {
                let host = t.points.map(|p| place(Vec3::from_array(p)));
                for p in host {
                    one.lo = one.lo.min(p);
                    one.hi = one.hi.max(p);
                }
                one.host.push(host);
                if board_ignores(&kind.name, &t.points.map(|p| from_skate(Vec3::from_array(p), 1.0))) {
                    continue;
                }
                one.native.push(NativeTriangle {
                    points: host.map(|p| to_skate(p, meters_per_unit).to_array()),
                    edges: t.edges, // Skate's own (load checked every triangle has them)
                    surface: t.surface,
                });
            }
            one.splines = kind
                .splines
                .iter()
                .map(|r| r.iter().map(|&p| to_skate(place(p), meters_per_unit).to_array()).collect())
                .collect();
            placed.objects.push(one);
        }
        Ok(placed)
    }

    /// The objects overlapping the host-space box (a world's area): all
    /// their triangles, the host-space ones of those whose rails the finder
    /// makes, and the splines of the others.
    pub fn near(&self, lo: Vec3, hi: Vec3) -> Near {
        let forced = forced_splines();
        let mut near = Near::default();
        for o in self.objects.iter().filter(|o| o.lo.cmple(hi).all() && o.hi.cmpge(lo).all()) {
            near.native.extend_from_slice(&o.native);
            if forced.unwrap_or(o.own_splines) {
                near.splines.extend(o.splines.iter().cloned());
            } else {
                near.host.extend_from_slice(&o.host);
            }
        }
        near
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn library() -> Option<Library> {
        let dir = std::path::PathBuf::from(std::env::var("SK_OBJECTS").ok()?);
        Some(Library::load(&dir).unwrap())
    }

    /// A flat 60 m square of ground at height 0, centred on the origin.
    fn ground() -> Vec<[Vec3; 3]> {
        let (a, b, c, d) = (Vec3::new(-30., -30., 0.), Vec3::new(30., -30., 0.), Vec3::new(30., 30., 0.), Vec3::new(-30., 30., 0.));
        vec![[a, b, c], [a, c, d]]
    }

    fn describe(rails: &[Vec<[f32; 3]>]) -> String {
        rails
            .iter()
            .map(|r| {
                let len: f32 = r.windows(2).map(|w| Vec3::from_array(w[0]).distance(Vec3::from_array(w[1]))).sum();
                let top = r.iter().map(|p| p[1]).fold(f32::MIN, f32::max);
                format!("{len:.1}m@{top:.2}")
            })
            .collect::<Vec<_>>()
            .join(" ")
    }

    /// `SK_OBJECTS=<skate-objects folder> cargo test --release objects -- --nocapture`
    #[test]
    fn objects_load() {
        let Some(lib) = library() else {
            eprintln!("SK_OBJECTS not set: skipped");
            return;
        };
        for k in &lib.kinds {
            assert!(!k.triangles.is_empty());
            let left_out: Vec<usize> = (0..k.triangles.len())
                .filter(|&i| board_ignores(&k.name, &k.triangles[i].points.map(|p| from_skate(Vec3::from_array(p), 1.0))))
                .collect();
            if !left_out.is_empty() {
                eprintln!("{}: {} of {} triangles left out of the board's collision: {:?}", k.name, left_out.len(), k.triangles.len(), left_out);
            }
        }
        eprintln!("{} kinds, {} splines", lib.kinds.len(), lib.kinds.iter().map(|k| k.splines.len()).sum::<usize>());
    }

    /// Every object standing on flat ground (upright, then tilted 30 degrees
    /// and lifted so it rests on the ground): the rails the finder sees, and
    /// Skate's splines.
    #[test]
    fn objects_rails() {
        let Some(lib) = library() else {
            eprintln!("SK_OBJECTS not set: skipped");
            return;
        };
        for tilt in [0f32, 30.] {
            eprintln!("--- tilted {tilt} degrees about the host x axis (found | splines)");
            for (kind, k) in lib.kinds.iter().enumerate() {
                let turn = Mat4::from_rotation_x(tilt.to_radians());
                let low = k
                    .triangles
                    .iter()
                    .flat_map(|t| t.points)
                    .map(|p| turn.transform_point3(from_skate(Vec3::from_array(p), 1.0)).z)
                    .fold(f32::MAX, f32::min);
                let m = Mat4::from_translation(Vec3::new(0., 0., -low)) * turn;
                let placed = Placed::new(&lib, &[SkObject { kind: kind as u32, transform: m.to_cols_array() }], 1.0).unwrap();
                let one = &placed.objects[0];
                let mut report = crate::smooth::Report::default();
                let found = crate::find_rails(&ground(), &one.host, 1.0, true, &mut report);
                let found: Vec<_> = found.into_iter().filter(|r| r.iter().any(|p| p[1] > 0.03)).collect(); // not the test ground's own edges
                let mark = if k.own_splines { "splines" } else { "found" };
                eprintln!("{:38} {mark:7} {:2} {} | {:2} {}", k.name, found.len(), describe(&found), one.splines.len(), describe(&one.splines));
            }
        }
    }

    /// Every object on a 7-wide grid 20 m apart, and grind.exe runs dropping
    /// onto each rail the finder sees (both ways):
    /// `SK_OBJECTS=<dir> SK_BATCH_OUT=<file> cargo test --release object_grind_batch -- --nocapture`
    /// writes the runs to SK_BATCH_OUT and the SK_PLACE string to SK_BATCH_OUT.place;
    /// each run line ends with "# kind name length".
    #[test]
    fn object_grind_batch() {
        let (Some(lib), Ok(out)) = (library(), std::env::var("SK_BATCH_OUT")) else {
            eprintln!("SK_OBJECTS or SK_BATCH_OUT not set: skipped");
            return;
        };
        let mut place = String::new();
        let mut runs = String::new();
        for (kind, k) in lib.kinds.iter().enumerate() {
            let at = Vec3::new((kind % 7) as f32 * 20. - 60., (kind / 7) as f32 * 20. - 60., 0.);
            let low = k.triangles.iter().flat_map(|t| t.points).map(|p| from_skate(Vec3::from_array(p), 1.0).z).fold(f32::MAX, f32::min);
            let lift = if low < -0.5 { -low } else { 0. }; // the pipes stand on end
            place += &format!("{kind} {} {} {} 0 0 0; ", at.x, at.y, at.z + lift);
            let m = Mat4::from_translation(at + Vec3::new(0., 0., lift));
            let placed = Placed::new(&lib, &[SkObject { kind: kind as u32, transform: m.to_cols_array() }], 1.0).unwrap();
            let mut report = crate::smooth::Report::default();
            let ground: Vec<_> = ground().iter().map(|t| t.map(|p| p + at)).collect();
            let found = crate::find_rails(&ground, &placed.objects[0].host, 1.0, true, &mut report);
            for rail in found {
                let pts: Vec<Vec3> = rail.iter().map(|p| Vec3::new(p[0], -p[2], p[1])).collect(); // Skate -> host
                let len: f32 = pts.windows(2).map(|w| w[0].distance(w[1])).sum();
                let top = pts.iter().map(|p| p.z).fold(f32::MIN, f32::max);
                if top < 0.15 || len < 1.0 {
                    continue;
                }
                for (a, b) in [(pts[0], pts[1]), (pts[pts.len() - 1], pts[pts.len() - 2])] {
                    let dir = (b - a).with_z(0.).normalize_or_zero();
                    if dir == Vec3::ZERO {
                        continue;
                    }
                    let start = a - dir * 0.8 + Vec3::new(0., 0., 0.5);
                    runs += &format!("{} {} {} {} 0 6 # {kind} {} {len:.1}\n", start.x, start.y, start.z, dir.y.atan2(dir.x), k.name);
                }
            }
        }
        std::fs::write(&out, runs).unwrap();
        std::fs::write(format!("{out}.place"), place).unwrap();
    }

    /// The finder's rails on the kinds in SK_KINDS ("13,20"), point by point (host axes):
    /// `SK_OBJECTS=<dir> SK_KINDS=13 cargo test --release object_rail_points -- --nocapture`
    #[test]
    fn object_rail_points() {
        let (Some(lib), Ok(kinds)) = (library(), std::env::var("SK_KINDS")) else {
            eprintln!("SK_OBJECTS or SK_KINDS not set: skipped");
            return;
        };
        for kind in kinds.split(',').filter_map(|k| k.trim().parse::<usize>().ok()) {
            let placed = Placed::new(&lib, &[SkObject { kind: kind as u32, transform: Mat4::IDENTITY.to_cols_array() }], 1.0).unwrap();
            let mut report = crate::smooth::Report::default();
            let found = crate::find_rails(&ground(), &placed.objects[0].host, 1.0, true, &mut report);
            eprintln!("--- {kind} {}", lib.kinds[kind].name);
            for rail in found.iter().filter(|r| r.iter().any(|p| p[1] > 0.15)) {
                let pts: Vec<String> = rail.iter().map(|p| format!("({:.3} {:.3} {:.3})", p[0], -p[2], p[1])).collect();
                eprintln!("found {} points: {}", rail.len(), pts.join(" "));
            }
            for rail in &placed.objects[0].splines {
                let pts: Vec<String> = rail.iter().map(|p| format!("({:.3} {:.3} {:.3})", p[0], -p[2], p[1])).collect();
                eprintln!("spline {} points: {}", rail.len(), pts.join(" "));
            }
        }
    }

    #[test]
    fn placement_moves_and_turns() {
        let Some(lib) = library() else {
            eprintln!("SK_OBJECTS not set: skipped");
            return;
        };
        // A flat rail turned 90 degrees about host z and moved: its host
        // bounds follow, and its Skate-space triangles are the same points.
        let kind = lib.kinds.iter().position(|k| k.name == "bf_DMO_Glbl_RailLongFlatLow").unwrap() as u32;
        let m = Mat4::from_translation(Vec3::new(100., 200., 10.)) * Mat4::from_rotation_z(90f32.to_radians());
        let placed = Placed::new(&lib, &[SkObject { kind, transform: m.to_cols_array() }], 1.0).unwrap();
        let o = &placed.objects[0];
        eprintln!("bounds {} .. {}", o.lo, o.hi);
        assert!(o.lo.z >= 10. - 1e-3 && o.hi.z <= 10. + 0.52);
        assert!(o.lo.x > 90. && o.hi.x < 110. && o.lo.y > 190. && o.hi.y < 210.);
        let host = from_skate(Vec3::from_array(o.native[0].points[0]), 1.0);
        assert!(host.cmpge(o.lo - 1e-3).all() && host.cmple(o.hi + 1e-3).all());
        assert!(placed.near(Vec3::splat(0.), Vec3::splat(50.)).native.is_empty());
        let scaled = Mat4::from_scale(Vec3::splat(2.));
        assert!(Placed::new(&lib, &[SkObject { kind, transform: scaled.to_cols_array() }], 1.0).is_err());
    }
}
