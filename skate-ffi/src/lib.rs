//! C interface to the Skate 3 engine (`skate_host::bridge::Session`) so a
//! non-Rust host, such as a GTA San Andreas ASI plugin, can run it.
//!
//! The session runs on a worker thread with a 32 MB stack, as IW4L runs it;
//! each call hands work to that thread and waits for the answer. Positions
//! crossing this boundary are in the host's space: Z up, in host units, with
//! `meters_per_unit` converting to Skate's Y-up metres (1.0 for San Andreas,
//! 0.0254 for MW2). Functions returning `c_int` give a value >= 0 on success
//! and -1 on failure; `sk_last_error` then says why. See include/skate_ffi.h.

mod board_export;
mod objects;
mod rails;
mod smooth;

use bevy::math::{Mat4, Quat, Vec3, Vec4};
use skate_host::bridge::{BoardPoseMode, CollisionBuilder, ControllerTransport, Controls, Pose, PreparedCollision, Session, Tow};
use std::cell::RefCell;
use std::ffi::{CStr, CString, c_char, c_int};
use std::panic::{AssertUnwindSafe, catch_unwind};
use std::path::PathBuf;
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::{Arc, Mutex, Once, mpsc};
use std::thread::JoinHandle;

/// IW4L gives every thread that runs Skate code this much stack.
const WORKER_STACK: usize = 32 * 1024 * 1024;
/// Most fixed steps one `sk_update` runs, so a long hitch can't stall the host.
const MAX_STEPS: c_int = 16;
const MAX_WIPEOUT_STEPS_PER_UPDATE: c_int = 2;
const MAX_BACKLOG_SECONDS: f32 = 0.15;

fn is_wipeout(state: u32) -> bool {
    (300..400).contains(&state)
}

/// Raw Xbox 360 pad state, laid out like XInput's `XINPUT_GAMEPAD`.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct SkControls {
    pub buttons: u16,
    pub triggers: [u8; 2],
    pub left: [i16; 2],
    pub right: [i16; 2],
}

/// The latest skater pose, in host space.
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct SkPose {
    pub tick: u64,
    pub root: [f32; 16],
    pub velocity: [f32; 3],
    pub bone_count: u32,
    pub has_camera: c_int,
    pub camera_position: [f32; 3],
    pub camera_forward: [f32; 3],
    pub camera_up: [f32; 3],
    pub camera_fov: f32,
}

/// One recorded engine tick's camera for a replay (SanAnskateas), host space.
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct SkReplayCamera {
    pub tick: u64,
    pub position: [f32; 3],
    pub forward: [f32; 3],
    pub up: [f32; 3],
    pub fov: f32,
}

// The header declares the same sizes; a mismatch would corrupt every call.
const _: () = assert!(size_of::<SkControls>() == 12);
const _: () = assert!(size_of::<SkPose>() == 136);
const _: () = assert!(size_of::<SkReplayCamera>() == 48);

/// What the installed world holds (see `sk_world_info`).
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct SkWorldInfo {
    pub generation: u32,
    pub triangles: u32,
    pub rails: u32,
    pub failures: u32,
    pub build_ms: f32,
}
const _: () = assert!(size_of::<SkWorldInfo>() == 20);

/// Last completed native character publication, without changing graph ownership.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct SkCharacterState {
    pub state: u32,
    pub filtered_state: u32,
    pub board_held: u32,
    pub busy_hands: [u32; 2],
    pub channels: u32,
    pub flags: u32,
    pub end_calls: u32,
    pub gesture: i32,
    pub stage: i32,
    pub hands: i32,
    pub direction: i32,
}
impl Default for SkCharacterState {
    fn default() -> Self {
        Self { state: 0, filtered_state: u32::MAX, board_held: 0, busy_hands: [0; 2],
            channels: 0, flags: 0, end_calls: 0, gesture: -1, stage: -1, hands: -1, direction: -1 }
    }
}
const _: () = assert!(size_of::<SkCharacterState>() == 48);

/// A world ready to install: its generation, collision and stats.
type Built = (u32, PreparedCollision, SkWorldInfo);

/// The skater's moment-to-moment state for the host's skateboard sounds (see
/// `sk_feedback`). Counters only go up: a change since the last call means
/// that many pops, landings... happened in between.
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct SkFeedback {
    pub state: u32,  // Skate's physical state number: 100s riding, 200s air, 300 bail, 400s grind, 500s off the board
    pub wheels: u32, // wheels touching the ground
    pub board_velocity: [f32; 3],
    pub board_spin: [f32; 3], // rad/s
    pub rider_velocity: [f32; 3],
    pub pops: u32,
    pub landings: u32,
    pub grinds: u32,
    pub bails: u32,
    pub pop_speed: f32,     // upward board speed of the last pop
    pub landing_speed: f32, // how hard the last landing hit
    pub bail_speed: f32,    // the body's speed when the last bail began
    pub landing_grade: u32, // the last landing: 0 none yet, 1 clean, 2 okay, 3 sketchy
    pub brake: f32,         // how hard the foot brake is on, 0-1
    pub dismounts: u32,     // steps off the board while riding (Y)
    pub bail_checks: [u32; 2], // Skate's wipeout checks behind the last bail, a bit per request number
    pub bail_first_check: u32, // the one that fired first, or u32::MAX (none: a car hit, say)
}
const _: () = assert!(size_of::<SkFeedback>() == 96);

/// Skate 3's score for the host's HUD (see `sk_score`).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct SkScore {
    pub trick: [u8; 64], // label of the last trick announced (Skate 3 text key), NUL-terminated
    pub tricks: u32,     // counts announcements
    pub converts: u32,   // counts announced tricks turning into another (trick holds the new one)
    pub sequences: u32,  // counts sequences landed (last_reward holds the newest's points)
    pub bails: u32,      // counts sequences cut short by a bail
    pub banks: u32,      // counts lines banked into the total
    pub stance: u32,     // of the last announcement: 1 switch, 2 fakie
    pub sequence_active: i32,
    pub sequence: f32,   // the running sequence's points, multiplier included
    pub line: f32,       // points landed in the current line
    pub total: f32,      // points of every sequence landed this session
    pub multiplier: f32,
    pub line_time: f32,  // the line timer, 1 full down to 0
    pub last_reward: f32, // points the last landed sequence earned
    pub banked: f32,     // points the last bank added to the total
}
impl Default for SkScore {
    fn default() -> Self {
        Self {
            trick: [0; 64],
            tricks: 0,
            converts: 0,
            sequences: 0,
            bails: 0,
            banks: 0,
            stance: 0,
            sequence_active: 0,
            sequence: 0.,
            line: 0.,
            total: 0.,
            multiplier: 1.,
            line_time: 0.,
            last_reward: 0.,
            banked: 0.,
        }
    }
}
const _: () = assert!(size_of::<SkScore>() == 120);

/// The session marker menu shown while LB is held (see `sk_marker`).
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct SkMarker {
    pub visible: i32,    // LB is held
    pub can_place: i32,  // LB + D-pad down places a marker here
    pub can_return: i32, // a marker is set: hold LB + D-pad up to go back to it
    pub progress: f32,   // 0..1 while holding to go back
}
const _: () = assert!(size_of::<SkMarker>() == 16);

/// A pop needs the board leaving the ground at least this fast upward (m/s);
/// rolling off a ledge isn't one.
const POP_SPEED: f32 = 1.0;

/// Turns each engine tick's state into the counters of `SkFeedback`/`SkScore`,
/// so events between two host frames aren't lost.
#[derive(Default)]
struct Tracker {
    push: SkPushState,
    preparing: bool,
    feedback: SkFeedback,
    score: SkScore,
    fall_speed: f32, // fastest downward board speed since leaving the ground
    banked: f32,     // Skate's total of completed lines, as last seen
    checks: u64,     // wipeout checks fired lately (see `SkFeedback::bail_checks`)
    first_check: u32,
    quiet: u32,      // steps since a check last fired
}

impl Tracker {
    fn tick(&mut self, session: &mut Session, mpu: f32) {
        let (active, foot, speed, preparing) = session.push_state();
        let foot = foot.map_or(-1, |i| i as i32);
        if foot >= 0 && foot != self.push.contact_foot {
            self.push.contacts[foot as usize] = self.push.contacts[foot as usize].wrapping_add(1);
        }
        self.push.active = u32::from(active);
        self.push.contact_foot = foot;
        self.push.speed = speed / mpu;
        self.preparing = preparing;
        // Checks can fire without a bail (one may be ignored while the last
        // bail's cooldown runs): two quiet seconds forget them.
        let checks = session.take_wipeout_checks();
        if checks != 0 {
            if self.checks == 0 {
                self.first_check = checks.trailing_zeros();
            }
            self.checks |= checks;
            self.quiet = 0;
        } else if self.checks != 0 {
            self.quiet += 1;
            if self.quiet > 120 {
                self.checks = 0;
            }
        }
        let f = session.feedback();
        let s = session.score();
        let host = |v: [f32; 3]| from_skate(Vec3::from_array(v), mpu).to_array();
        let riding = |x: u32| (100..=105).contains(&x);
        let air = |x: u32| (200..=202).contains(&x);
        let grind = |x: u32| (400..=405).contains(&x);
        let (was, now) = (self.feedback.state, f.state);
        let up = f.board_velocity[1];
        let out = &mut self.feedback;
        if air(now) {
            self.fall_speed = self.fall_speed.max(-up);
        }
        if (riding(was) || grind(was)) && air(now) && up > POP_SPEED {
            out.pops += 1;
            out.pop_speed = up / mpu;
        }
        if (air(was) && (riding(now) || grind(now))) || (grind(was) && riding(now)) {
            out.landings += 1;
            out.landing_speed = self.fall_speed.max(f.closing_speed) / mpu;
        }
        if !grind(was) && grind(now) {
            out.grinds += 1;
        }
        if was != 300 && now == 300 {
            out.bails += 1;
            out.bail_speed = Vec3::from_array(f.rider_velocity).length() / mpu;
            out.bail_checks = [self.checks as u32, (self.checks >> 32) as u32];
            out.bail_first_check = if self.checks != 0 { self.first_check } else { u32::MAX };
            self.checks = 0;
        }
        if riding(was) && (500..=502).contains(&now) {
            out.dismounts += 1;
        }
        if !air(now) {
            self.fall_speed = 0.;
        }
        out.brake = f.brake;
        out.state = now;
        out.wheels = f.wheels;
        out.board_velocity = host(f.board_velocity);
        out.board_spin = to_host_axis(f.board_spin);
        out.rider_velocity = host(f.rider_velocity);
        if f.landing_grade != 0 {
            out.landing_grade = f.landing_grade; // only set on the landing's own step: keep it
        }

        let score = &mut self.score;
        if s.modified_trick || s.new_trick {
            score.trick = [0; 64];
            let name = s.trick.as_bytes();
            let n = name.len().min(63);
            score.trick[..n].copy_from_slice(&name[..n]);
            score.stance = u32::from(s.switch) | u32::from(s.fakie) << 1;
        }
        if s.new_trick {
            score.tricks += 1;
        }
        if s.modified_trick {
            score.converts += 1;
        }
        if s.close_tricks {
            score.bails += 1;
        } else if score.sequence_active != 0 && !s.sequence_active {
            score.sequences += 1;
            score.total += s.last_reward;
        }
        if s.total > self.banked + 0.5 {
            score.banks += 1;
            score.banked = s.total - self.banked;
        }
        self.banked = s.total;
        score.sequence_active = i32::from(s.sequence_active);
        score.sequence = s.sequence;
        score.line = s.line;
        score.multiplier = s.multiplier;
        score.line_time = s.line_time;
        score.last_reward = s.last_reward;
    }

    /// After a teleport: the state is new, but nothing happened.
    fn reset_state(&mut self, session: &Session) {
        self.push.active = 0;
        self.preparing = false;
        self.push.contact_foot = -1;
        self.feedback.state = session.feedback().state;
        self.fall_speed = 0.;
    }
}

/// An axis (angular velocity) from Skate's Y-up space: turned, not scaled.
fn to_host_axis(v: [f32; 3]) -> [f32; 3] {
    [v[0], -v[2], v[1]]
}

#[derive(Clone, Copy, Default)]
struct CharacterInput {
    selections: [u8; 4],
    held: u8,
    pressed: u8,
    neutral: bool,
}

struct Worker {
    session: Session,
    transport: ControllerTransport,
    accumulated: f32,
    pending: Option<mpsc::Receiver<Result<Built, String>>>,
    world: SkWorldInfo,
    track: Tracker,
    meters_per_unit: f32,
    filter: Arc<AtomicU32>, // sk_set_input_filter's flags, read at each update
    tow: Arc<Mutex<Option<Tow>>>, // sk_set_tow's, read at each update and step
    character: Arc<Mutex<CharacterInput>>,
}

impl Worker {
    fn apply_character_input(&mut self) {
        let mut input = self.character.lock().unwrap_or_else(|e| e.into_inner());
        let pressed = std::mem::take(&mut input.pressed);
        self.session.set_character_input(input.selections, input.held, pressed);
    }

    fn advance(&mut self) -> Result<(), String> {
        self.apply_character_input();
        self.session.advance()?;
        self.track.tick(&mut self.session, self.meters_per_unit);
        Ok(())
    }

    fn install(&mut self, (generation, prepared, info): Built) -> Result<(), String> {
        if generation <= self.world.generation {
            return Ok(()); // a newer world is already in
        }
        self.session.install_collision(prepared)?;
        self.world = SkWorldInfo { failures: self.world.failures, ..info };
        Ok(())
    }

    /// Installs a background build if one has finished. A failed build keeps
    /// the current world and is only counted.
    fn install_built(&mut self) -> Result<(), String> {
        let Some(receiver) = &self.pending else { return Ok(()) };
        match receiver.try_recv() {
            Ok(Ok(built)) => {
                self.pending = None;
                self.install(built)
            }
            Ok(Err(_)) | Err(mpsc::TryRecvError::Disconnected) => {
                self.pending = None;
                self.world.failures += 1;
                Ok(())
            }
            Err(mpsc::TryRecvError::Empty) => Ok(()),
        }
    }
}

// ------------------------------------------------------------------- rig

/// A host skeleton bone for `sk_rig_setup`.
#[repr(C)]
pub struct SkRigBone {
    pub skate: *const c_char,       // Skate bone it follows; null: rides on its parent
    pub skate_child: *const c_char, // Skate bone at the end of its segment; null: none
    pub parent: i32,                // index earlier in the array, or -1
    pub child: i32,                 // host bone at the end of its segment, or -1
    pub bind: [f32; 16],            // bind pose in the host model's space, column-major
}

struct RigBone {
    skate: Option<String>,
    skate_child: Option<String>,
    parent: Option<usize>,
    child: Option<usize>,
    bind: Mat4,
}

/// A host skeleton fitted to the Skate skater, like the mashup's MW2 soldier
/// (render_anim/src/skate/rig.rs): each mapped bone's bind segment is turned
/// onto the skater's reference segment, then the skater's solved pose drives it.
/// One arm solved from the skater's joint positions instead of rotations (see
/// `sk_rig_pose`): host bone indices, and the host's bind directions.
struct Arm {
    side: &'static str, // "LEFT" or "RIGHT"
    upper: usize,
    fore: usize,
    hand: usize,
    clavicle: Option<usize>, // the upper arm's parent, if it follows the skater
    helper: Option<usize>,   // an unmapped bone on the shoulder joint, which takes part of the upper arm's turn
    seat: Vec3,              // a carried board's shift in this hand's own axes (host units), see RIGHT_HAND_SEAT
    palm: Vec3,              // centre of the palm surface for airborne deck-edge grips (host units)
    upper_dir: Vec3,    // shoulder to elbow, host bind (model space)
    fore_dir: Vec3,     // elbow to wrist
    hinge: Vec3,        // elbow axis: bending around it swings the forearm forward
    upper_len: f32,     // host bone lengths
    fore_len: f32,
    reach_ratio: f32,   // host arm length / the skater's
}

/// How strongly the host's arms follow the skater (see `sk_rig_tuning`).
#[derive(Clone, Copy)]
struct ArmTuning {
    elbow_follow: f32,    // 0: elbows hang naturally, 1: point like the skater's
    clavicle_follow: f32, // 0: shoulders ride the chest, 1: move like the skater's
}

struct Rig {
    bones: Vec<RigBone>,
    facing: bevy::math::Quat,              // host model forward onto the skater's
    height_ratio: f32,                     // host hips-over-toes height / the skater's
    bind_up: Vec3,                        // measured host body up, not an assumed model-space axis
    arms: Vec<Arm>,
    chest: Option<usize>,                  // the host bone following SPINE2
    spine: Option<usize>,                  // the host bone following SPINE (a grab leans the body about it)
    tuning: ArmTuning,
    reference: std::collections::HashMap<String, Mat4>, // skater bind pose (Skate space), from rig.json
}

impl Rig {
    /// Whether host bone `i` is `ancestor` or hangs below it.
    fn below(&self, i: usize, ancestor: usize) -> bool {
        let mut at = Some(i);
        while let Some(b) = at {
            if b == ancestor {
                return true;
            }
            at = self.bones[b].parent;
        }
        false
    }
}

// Carry the skater's wrist with the shortest turn from the authored
// forearm to CJ's solved one. Twisting CJ's forearm about its length leaves
// the wrist at the IK target while sharing the palm roll across the skin.
fn retarget_wrist(forearm: Quat, axis: Vec3, skate_axis: Vec3, skate_hand: Quat) -> (Quat, Quat) {
    let target = Quat::from_rotation_arc(skate_axis, axis) * skate_hand;
    let delta = (target * forearm.inverse()).normalize();
    let xyz = Vec3::new(delta.x, delta.y, delta.z);
    let axial = axis * xyz.dot(axis);
    let twist = Quat::from_xyzw(axial.x, axial.y, axial.z, delta.w);
    let twist = if twist.length_squared() > 1e-8 { twist.normalize() } else { Quat::IDENTITY };
    let swing = (delta * twist.inverse()).normalize();
    // The old mesh has a rigid wrist seam. Bound the bend without taking out
    // the authored palm roll, which distinguishes many of the gestures.
    let bend_limit = 65_f32.to_radians();
    let bend = Quat::IDENTITY.angle_between(swing);
    let swing = Quat::IDENTITY.slerp(swing, (bend_limit / bend.max(bend_limit)).min(1.0));
    // sin(roll) is continuous across the signed +/-180-degree boundary.
    let roll = 2.0 * twist.w * Vec3::new(twist.x, twist.y, twist.z).dot(axis);
    let forearm_roll = Quat::from_axis_angle(axis, 0.55 * roll);
    let forearm_with_roll = (forearm_roll * forearm).normalize();
    let wrist = (swing * twist * forearm).normalize();
    let wrist_limit = 105_f32.to_radians();
    let angle = forearm_with_roll.angle_between(wrist);
    let wrist = forearm_with_roll.slerp(wrist, wrist_limit / angle.max(wrist_limit));
    (forearm_with_roll, wrist)
}

#[derive(serde::Deserialize)]
struct ReferenceBone {
    name: String,
    bind: [f32; 16],
}

/// A skeleton's body frame, from bone positions by Skate name: up runs hips
/// to chest, forward heel to toe (both feet), right = forward x up.
fn body_frame(pos: impl Fn(&str) -> Option<Vec3>) -> Option<bevy::math::Mat3> {
    let up = (pos("SPINE2")? - pos("HIPS")?).try_normalize()?;
    let toes = (pos("LEFTTOEBASE")? - pos("LEFTFOOT")?) + (pos("RIGHTTOEBASE")? - pos("RIGHTFOOT")?);
    let forward = (toes - up * toes.dot(up)).try_normalize()?;
    Some(bevy::math::Mat3::from_cols(forward.cross(up), forward, up))
}

/// Push top speed as a share of Skate 3's own (MaxPushableSpeed, 8.5 m/s in
/// every difficulty); each kick's target speed scales with it, so it takes
/// about the same number of kicks. 10.35 m/s (user 2026-10-09; 9.35 before
/// that); a head-on curb at full push beats Easy's 9.0 m/s impact
/// forgiveness and bails.
const PUSH_SPEED: f32 = 10.35 / 8.5;
/// `sk_set_input_filter` flag: the host is aiming a gun (see
/// `InputFrame::aim_filter`).
const INPUT_AIMING: u32 = 1;

/// How much speed one kick can add, as a share of Skate 3's own
/// (MaxPushDVStart/End). Barely changes the kick count on Easy (0.65 still
/// reached top on the same kick: kicks there stop at the animation's target).
const PUSH_POWER: f32 = 1.0;

/// A rig constant, which test runs can override through the environment
/// variable SK_<name> (the plugin's -sktest scripts set them).
fn tuned(name: &str, default: f32) -> f32 {
    std::env::var(format!("SK_{name}")).ok().and_then(|v| v.parse::<f32>().ok()).filter(|v| v.is_finite()).unwrap_or(default)
}

fn ground_double_cache_path(
    s: &SkSession,
    rig: &Rig,
    slot: usize,
) -> Option<PathBuf> {
    use std::hash::{Hash, Hasher};

    let mut key =
        std::collections::hash_map::DefaultHasher::new();

    "ground-double-v1".hash(&mut key);
    s.root.hash(&mut key);
    s.meters_per_unit.to_bits().hash(&mut key);
    rig.facing.to_array().map(f32::to_bits).hash(&mut key);
    rig.tuning.elbow_follow.to_bits().hash(&mut key);
    rig.tuning.clavicle_follow.to_bits().hash(&mut key);
    rig.bones.len().hash(&mut key);

    tuned("BOARD_VISUAL_SCALE", 1.20)
        .to_bits().hash(&mut key);

    for bone in &rig.bones {
        bone.skate.hash(&mut key);
        bone.skate_child.hash(&mut key);
        bone.parent.hash(&mut key);
        bone.child.hash(&mut key);

        bone.bind.to_cols_array()
            .map(f32::to_bits)
            .hash(&mut key);
    }

    let folder = PathBuf::from(
        std::env::var_os("LOCALAPPDATA")?
    ).join("SanAnskateas")
     .join("DoubleGrabCache-Dynamic-v3");

    Some(folder.join(
        format!("{:016x}-{}.json", key.finish(), slot)
    ))
}

unsafe fn optional_name(p: *const c_char) -> Option<String> {
    (!p.is_null()).then(|| unsafe { CStr::from_ptr(p) }.to_string_lossy().into_owned())
}

/// The rail finder was tuned on MW2 maps, in inches.
const RAIL_UNITS_PER_METER: f32 = 1.0 / 0.0254;

/// Finds rails in host-space triangles and builds Skate collision from both,
/// with the placed objects in the same area.
fn prepare_world(
    builder: CollisionBuilder,
    host: Arc<Vec<[[f32; 3]; 3]>>,
    placed: Arc<objects::Placed>,
    meters_per_unit: f32,
    generation: u32,
) -> Result<Built, String> {
    let started = std::time::Instant::now();
    // San Andreas' rough seams and wobbly rails evened out first (smooth.rs);
    // SK_SMOOTH=0 in the environment turns it off, for comparing.
    let mut host: Vec<[Vec3; 3]> = host.iter().map(|t| t.map(Vec3::from_array)).collect();
    let (mut lo, mut hi) = (Vec3::splat(f32::MAX), Vec3::splat(f32::MIN));
    for p in host.iter().flatten() {
        lo = lo.min(*p);
        hi = hi.max(*p);
    }
    let margin = Vec3::splat(5.0 / meters_per_unit);
    let near = placed.near(lo - margin, hi + margin);
    let smoothing = tuned("SMOOTH", 1.0) != 0.0;
    let mut report = smooth::Report::default();
    if smoothing {
        smooth::weld(&mut host, 1.0 / meters_per_unit, &mut report);
    }
    smooth::drop_copies(&mut host, 1.0 / meters_per_unit);
    // Placed objects' rails: found like the host's (all their triangles join
    // the search unchanged, so the ground around them counts), or Skate's own
    // splines for the objects the finder sees nothing on (objects.rs).
    let mut rails = find_rails(&host, &near.host, meters_per_unit, smoothing, &mut report);
    rails.extend(near.splines);
    // Faceless curb steps get a wall (smooth.rs), after the rails so lips
    // are found as before. SK_CURBS=0 in the environment leaves them open.
    if tuned("CURBS", 1.0) != 0.0 {
        smooth::close_steps(&mut host, 1.0 / meters_per_unit);
    }
    let native = near.native;
    let tris: Vec<[[f32; 3]; 3]> = host
        .iter()
        .filter_map(|t| {
            let p = t.map(|v| to_skate(v, meters_per_unit));
            let area = (p[1] - p[0]).cross(p[2] - p[0]).length_squared();
            (area > 1e-12).then(|| p.map(|v| v.to_array()))
        })
        .collect();
    let mut info = SkWorldInfo {
        generation,
        triangles: (tris.len() + native.len()) as u32,
        rails: rails.len() as u32,
        ..SkWorldInfo::default()
    };
    let prepared = builder.build_with_native(tris, rails, native)?;
    info.build_ms = started.elapsed().as_secs_f32() * 1000.0;
    Ok((generation, prepared, info))
}

/// Grind rails (Skate space) over host-space triangles plus `extra` ones
/// (placed objects: searched but never welded or smoothed as triangles).
fn find_rails(
    host: &[[Vec3; 3]],
    extra: &[[Vec3; 3]],
    meters_per_unit: f32,
    smoothing: bool,
    report: &mut smooth::Report,
) -> Vec<Vec<[f32; 3]>> {
    let to_rail_units = meters_per_unit * RAIL_UNITS_PER_METER;
    let rail_space: Vec<[Vec3; 3]> = host.iter().chain(extra).map(|t| t.map(|p| p * to_rail_units)).collect();
    let (found, _) = rails::find(&rail_space);
    let mut found: Vec<Vec<Vec3>> = found.into_iter().map(|rail| rail.into_iter().map(|p| p / to_rail_units).collect()).collect();
    if smoothing {
        found = smooth::smooth_rails(found, 1.0 / meters_per_unit, report);
    }
    found.iter().map(|rail| rail.iter().map(|p| to_skate(*p, meters_per_unit).to_array()).collect()).collect()
}

/// Finite host-space triangles from 9 floats each.
unsafe fn host_triangles(triangles: *const f32, triangle_count: u32) -> Result<Vec<[[f32; 3]; 3]>, String> {
    let flat = unsafe { slice(triangles, count(triangle_count, 9)?) }?;
    Ok(flat
        .chunks_exact(9)
        .map(|t| [[t[0], t[1], t[2]], [t[3], t[4], t[5]], [t[6], t[7], t[8]]])
        .filter(|t| t.iter().flatten().all(|v| v.is_finite()))
        .collect())
}

type Job = Box<dyn FnOnce(&mut Worker) + Send>;

/// What the per-frame getters read, copied from the engine after its last
/// step (they never wait for a step under way: see `sk_update_async`).
#[derive(Clone, Copy, Default)]
struct Snapshot {
    push: SkPushState,
    preparing: bool,
    feedback: SkFeedback,
    score: SkScore,
    marker: SkMarker,
    world: SkWorldInfo,
    character: Option<u32>,
    character_state: SkCharacterState,
}

impl Worker {
    fn snapshot(&self) -> Snapshot {
        let m = self.session.marker();
        let c = self.session.character_state();
        Snapshot {
            push: self.track.push,
            preparing: self.track.preparing,
            feedback: self.track.feedback,
            score: self.track.score,
            marker: SkMarker {
                visible: c_int::from(m.visible),
                can_place: c_int::from(m.can_place),
                can_return: c_int::from(m.can_return),
                progress: m.progress,
            },
            world: self.world,
            character: self.session.character_gesture(),
            character_state: SkCharacterState {
                state: c.state, filtered_state: c.filtered_state, board_held: c.board_held,
                busy_hands: c.busy_hands, channels: c.channels, flags: c.flags,
                end_calls: c.end_calls, gesture: c.gesture, stage: c.stage,
                hands: c.hands, direction: c.direction,
            },
        }
    }

    /// SanAnskateas addition: hands the engine the host's latest `sk_set_tow`;
    /// while skitching, the stick x the tow steers with.
    fn take_tow(&mut self) -> Option<f32> {
        let tow = self.tow.lock().map(|t| *t).unwrap_or(None);
        self.session.set_tow(tow);
        self.session.tow_steer()
    }

    /// `sk_update`'s work: `dt` seconds of host time in fixed steps.
    fn update(&mut self, dt: f32, asynchronous: bool) -> Result<Stepped, String> {
        self.install_built()?;
        let mut frame = self.transport.poll();
        if self.character.lock().unwrap_or_else(|e| e.into_inner()).neutral {
            frame.neutralize();
        }
        if self.filter.load(Ordering::Relaxed) & INPUT_AIMING != 0 {
            frame.aim_filter();
        }
        let controller = frame.controller().map_or(-1, |i| i as c_int);
        if let Some(steer) = self.take_tow() {
            frame.skitch_filter(steer);
        }
        self.session.collect(frame, dt);
        self.accumulated = (self.accumulated + dt).min(MAX_BACKLOG_SECONDS);
        let mut steps = 0;
        let mut previous = None;
        // The engine's camera can change the period, so re-read it.
        while steps < MAX_STEPS && self.accumulated >= self.session.period() {
            // Yield after a small batch of ragdoll steps so the host can use a fresh pose.
            if asynchronous && is_wipeout(self.track.feedback.state) && steps >= MAX_WIPEOUT_STEPS_PER_UPDATE {
                break;
            }
            let period = self.session.period();
            if !(period > 0.) {
                return Err(format!("the skate engine reported a step period of {period}"));
            }
            if asynchronous && steps > 0 {
                previous = Some(self.session.pose());
            }
            self.accumulated -= period;
            self.advance()?;
            steps += 1;
        }
        let fraction = asynchronous.then(|| (self.accumulated / self.session.period()).clamp(0.0, 1.0));
        Ok(Stepped { steps, controller, pose: (steps > 0).then(|| self.session.pose()), previous, fraction,
            snapshot: self.snapshot() })
    }
}

/// An update's result, handed back to the host thread.
struct Stepped {
    steps: c_int,
    controller: c_int,
    pose: Option<Pose>,
    previous: Option<Pose>,
    fraction: Option<f32>,
    snapshot: Snapshot,
}

pub struct SkSession {
    jobs: Option<mpsc::Sender<Job>>,
    thread: Option<JoinHandle<()>>,
    meters_per_unit: f32,
    generation: u32, // of the last world requested
    root: PathBuf,   // the converted Skate 3 data
    rig: Option<Rig>,
    ground_air_pose: [Option<Vec<Mat4>>; 2],
    ground_air_stance_key: u32,
    ground_air_stance_stable: bool,
    ground_air_last_slot: Option<usize>,
    ground_air_blend: f32,
    ground_air_cache_checked: [bool; 2],
    rig_debug: Vec<f32>, // per arm, from the last sk_rig_pose (see sk_rig_debug)
    board: Option<Board>, // loaded by sk_board_mesh
    board_shift: Mat4, // moves the board into the host's hand (root-relative host space), from the last sk_rig_pose
    controller: c_int,
    pose: Option<SkPose>,
    bones: Vec<[f32; 16]>,
    names: Vec<String>,
    c_names: Vec<CString>,
    state: CString,
    board_mode: BoardPoseMode,
    animation: Option<String>,
    animation_phase: f32,
    christ_extension: f32,
    christ_gesture_fit: [f32; 2],
    push_arm_fit: f32,
    handcuffs_fit: f32,
    foot_support: [f32; 2],
    grab_hands: [bool;2],
    grab_weight: f32,
    grab_hand_weight: [f32; 2],
    push_contact: [f32; 2],
    ground_plant: [f32; 8],
    replay_grips: [f32; 14],
    replay_deck_joint: Option<usize>,
    render_time: f64,
    contact_time: f64,
    contact_body_shift: Vec3,
    objects: Option<Arc<objects::Library>>, // sk_objects_load
    placed: Arc<objects::Placed>,           // sk_objects_set
    last_host: Option<Arc<Vec<[[f32; 3]; 3]>>>, // the newest world's host triangles, rebuilt with new objects
    inflight: Option<mpsc::Receiver<Result<Stepped, String>>>, // sk_update_async's step under way
    pending_dt: f32, // host time accumulated while a wipeout update is still running
    unreported: c_int, // steps another call took the results of, not yet counted by an update
    latest: Option<Pose>,
    previous: Option<Pose>,
    fraction: Option<f32>,
    unpublished: bool,
    snapshot: Snapshot,
    filter: Arc<AtomicU32>, // sk_set_input_filter, shared with the engine thread
    tow: Arc<Mutex<Option<Tow>>>, // sk_set_tow, shared with the engine thread
    character: Arc<Mutex<CharacterInput>>,
}

thread_local! {
    static LAST_ERROR: RefCell<CString> = RefCell::new(CString::default());
}
static PANIC: Mutex<String> = Mutex::new(String::new());

/// Remembers the last engine panic so a crashed worker can say why.
fn install_panic_hook() {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| {
        let default = std::panic::take_hook();
        std::panic::set_hook(Box::new(move |info| {
            if let Ok(mut last) = PANIC.lock() {
                *last = info.to_string();
            }
            default(info);
        }));
    });
}

fn crashed() -> String {
    let why = PANIC.lock().map(|p| p.clone()).unwrap_or_default();
    format!("the skate engine stopped: {why}")
}

fn cstring(s: &str) -> CString {
    CString::new(s.replace('\0', " ")).unwrap_or_default()
}

fn report<T>(result: Result<T, String>, failed: T) -> T {
    result.unwrap_or_else(|e| {
        LAST_ERROR.with(|last| *last.borrow_mut() = cstring(&e));
        failed
    })
}

fn to_skate(p: Vec3, meters_per_unit: f32) -> Vec3 {
    Vec3::new(p.x, p.z, -p.y) * meters_per_unit
}

fn from_skate(p: Vec3, meters_per_unit: f32) -> Vec3 {
    Vec3::new(p.x, -p.z, p.y) / meters_per_unit
}

/// Skate's Y-up axes written in the host's Z-up axes.
fn basis() -> Mat4 {
    Mat4::from_cols(Vec4::X, Vec4::Z, -Vec4::Y, Vec4::W)
}

fn count(n: u32, per: usize) -> Result<usize, String> {
    (n as usize).checked_mul(per).ok_or_else(|| "count is too large".into())
}

unsafe fn slice<'a, T>(p: *const T, n: usize) -> Result<&'a [T], String> {
    if n == 0 {
        return Ok(&[]);
    }
    if p.is_null() {
        return Err("null pointer passed with a non-zero count".into());
    }
    Ok(unsafe { std::slice::from_raw_parts(p, n) })
}

unsafe fn path(p: *const c_char) -> Result<PathBuf, String> {
    if p.is_null() {
        return Err("assets_dir is null".into());
    }
    let s = unsafe { CStr::from_ptr(p) }
        .to_str()
        .map_err(|_| "assets_dir is not UTF-8")?;
    Ok(PathBuf::from(s))
}

unsafe fn handle<'a>(session: *mut SkSession) -> Result<&'a mut SkSession, String> {
    unsafe { session.as_mut() }.ok_or_else(|| "session is null".into())
}

type Collision = (Vec<[[f32; 3]; 3]>, Vec<Vec<[f32; 3]>>);

/// Host-space triangles (9 floats each) and rails (points, with one length
/// per rail) as the Skate-space arrays the engine takes.
unsafe fn collision(
    triangles: *const f32,
    triangle_count: u32,
    rail_points: *const f32,
    rail_lengths: *const u32,
    rail_count: u32,
    meters_per_unit: f32,
) -> Result<Collision, String> {
    let flat = unsafe { slice(triangles, count(triangle_count, 9)?) }?;
    let tris = flat
        .chunks_exact(9)
        .filter_map(|t| {
            let p = [0, 3, 6].map(|i| to_skate(Vec3::from_slice(&t[i..i + 3]), meters_per_unit));
            let area = (p[1] - p[0]).cross(p[2] - p[0]).length_squared();
            (p.iter().all(|v| v.is_finite()) && area > 1e-12).then(|| p.map(|v| v.to_array()))
        })
        .collect();
    let lengths = unsafe { slice(rail_lengths, rail_count as usize) }?;
    let total = lengths
        .iter()
        .try_fold(0usize, |sum, &n| sum.checked_add(n as usize))
        .ok_or("rail lengths are too large")?;
    let points = unsafe { slice(rail_points, total.checked_mul(3).ok_or("rails are too large")?) }?;
    let mut rails = Vec::with_capacity(lengths.len());
    let mut at = 0;
    for &n in lengths {
        let end = at + n as usize * 3;
        let rail: Vec<[f32; 3]> = points[at..end]
            .chunks_exact(3)
            .map(|p| to_skate(Vec3::from_slice(p), meters_per_unit).to_array())
            .collect();
        at = end;
        if rail.len() >= 2 && rail.iter().flatten().all(|v| v.is_finite()) {
            rails.push(rail);
        }
    }
    Ok((tris, rails))
}

fn run(mut worker: Worker, jobs: mpsc::Receiver<Job>) {
    while let Ok(job) = jobs.recv() {
        // After a panic the engine's state is unknown: stop, and let every
        // later call report the crash.
        if catch_unwind(AssertUnwindSafe(|| job(&mut worker))).is_err() {
            return;
        }
    }
}

impl SkSession {
    /// Runs `job` on the engine thread and waits for its answer (after any
    /// step `sk_update_async` started: its results are taken first).
    fn call<R: Send + 'static>(
        &mut self,
        job: impl FnOnce(&mut Worker) -> Result<R, String> + Send + 'static,
    ) -> Result<R, String> {
        // Its steps are counted by the next update: dropped, that update said
        // 0 steps, the host kept showing the old pose and the next frame
        // jumped two steps (a hitch at every world queued, 4 a second near
        // traffic: the user's "jittering", 2026-10-11).
        self.unreported += self.settle()?;
        let jobs = self.jobs.as_ref().ok_or("the session is closed")?;
        let (reply, answer) = mpsc::sync_channel(1);
        jobs.send(Box::new(move |worker| {
            let result = job(worker);
            let _ = reply.send((result, worker.snapshot()));
        }))
        .map_err(|_| crashed())?;
        let (result, snapshot) = answer.recv().map_err(|_| crashed())?;
        self.snapshot = snapshot;
        result
    }

    /// Waits for the step `sk_update_async` started, if any, and keeps its
    /// results. Returns how many fixed steps it ran.
    fn settle(&mut self) -> Result<c_int, String> {
        let Some(answer) = self.inflight.take() else { return Ok(0) };
        let stepped = answer.recv().map_err(|_| crashed())??;
        self.keep(stepped)
    }

    fn keep(&mut self, stepped: Stepped) -> Result<c_int, String> {
        self.controller = stepped.controller;
        self.snapshot = stepped.snapshot;
        // Not shown until the host asks (sk_get_pose): every getter (rig,
        // board, bones) then gives the pose the host placed its camera by.
        // Stored here, a call settling a step mid-frame (a world queued after
        // the host's update) had CJ and the board drawn a step ahead of the
        // camera that frame (the user's "jittering", 2026-10-11).
        self.fraction = stepped.fraction;
        if let Some(pose) = stepped.pose {
            let previous = self.latest.replace(pose);
            self.previous = stepped.previous.or(previous);
            self.unpublished = true;
        }
        Ok(stepped.steps)
    }

    /// Publishes one shared sample for the camera, board skin and rig/contact solvers.
    fn store(&mut self, p: &Pose, previous: Option<&Pose>, fraction: f32) -> Result<(), String> {
        if !p.root.is_finite() || p.bones.iter().any(|b| !b.is_finite()) {
            return Err("the skate engine produced a non-finite pose".into());
        }
        let previous = previous.filter(|old| old.tick.checked_add(1) == Some(p.tick)
            && old.names == p.names && old.bones.len() == p.bones.len()
            && old.root.w_axis.distance_squared(p.root.w_axis) < 4.0);
        let t = if previous.is_some() { fraction } else { 1.0 };
        let old = previous.unwrap_or(p);
        let mix = |a: f32, b: f32| a + (b - a) * t;
        let flag = |x: bool| if x { 1.0 } else { 0.0 };
        let previous_render_time = self.render_time;

        self.render_time = old.tick as f64
            + (p.tick - old.tick) as f64 * f64::from(t);

        let gesture_dt =
            (self.render_time - previous_render_time)
                .clamp(0.0, 6.0) as f32;

        let channels = self.snapshot.character_state.channels;

        // Channel bits: both arms, right arm, left arm.
        for side in 0..2 {
            let mask = if side == 0 { 5 } else { 3 };

            let target = if channels & mask != 0 {
                1.0_f32
            } else {
                0.0_f32
            };

            let step = gesture_dt / 6.0;

            self.christ_gesture_fit[side] +=
                (target - self.christ_gesture_fit[side])
                    .clamp(-step, step);
        }
        let mpu = self.meters_per_unit;
        // Use the actual held Christ clip, never triggers, stance, or the shared
        // ChristAir attribute (which also labels No Foot Air). Fade with engine
        // time rather than render calls, including the native exit transition.
        let held_christ = p.board_mode == BoardPoseMode::AirGrab
            && p.animation.as_deref().is_some_and(|name| name.contains("GR_DSMNT_CHRIST_") && name.ends_with("_0_CYC"));
        let ticks = self.pose.as_ref().map_or(0, |old| p.tick.saturating_sub(old.tick));
        let riding = p.board_mode == BoardPoseMode::Riding;
        let push = riding && p.push_active;
        let cuffs = riding
            && !push
            && self.snapshot.character == Some(17)
            && self.snapshot.character_state.hands == 0;
        let fit_step = (gesture_dt / 9.0).min(1.0);
        let push_step = (ticks as f32 / if push { 4.0 } else { 8.0 }).min(1.0);
        self.push_arm_fit += ((if push { 1.0 } else { 0.0 }) - self.push_arm_fit).clamp(-push_step, push_step);
        self.handcuffs_fit += ((if cuffs { 1.0 } else { 0.0 }) - self.handcuffs_fit).clamp(-fit_step, fit_step);
        if !riding || self.snapshot.character.is_some() { self.push_arm_fit = 0.0; }
        if !riding
            || push
            || self.snapshot.character.is_some_and(|g| g != 17)
            || (self.snapshot.character == Some(17)
                && self.snapshot.character_state.hands != 0)
        {
            self.handcuffs_fit = 0.0;
        }
        let target = if held_christ { 1.0 } else { 0.0 };
        let step = (ticks as f32 / 9.0).min(1.0);
        self.christ_extension += (target - self.christ_extension).clamp(-step, step);
        if p.board_mode != BoardPoseMode::AirGrab { self.christ_extension = 0.0; }
        let b = basis();
        let source_root = render_transform(old.root, p.root, t);
        let mut root = b * source_root * b.inverse();
        root.w_axis = from_skate(source_root.w_axis.truncate(), mpu).extend(1.);
        let mut pose = SkPose {
            tick: p.tick,
            root: root.to_cols_array(),
            velocity: from_skate(p.velocity, mpu).to_array(),
            bone_count: p.bones.len() as u32,
            ..SkPose::default()
        };
        if let Some((mut position, axes, mut fov)) = p.camera {
            let (mut forward, mut up) = (axes.z_axis, axes.y_axis);
            if let Some((prior_position, prior_axes, prior_fov)) = old.camera {
                position = prior_position.lerp(position, t);
                forward = prior_axes.z_axis.lerp(forward, t).normalize_or(forward);
                up = prior_axes.y_axis.lerp(up, t);
                up = (up - forward * up.dot(forward)).normalize_or(axes.y_axis);
                fov = mix(prior_fov, fov);
            }
            pose.has_camera = 1;
            pose.camera_position = from_skate(position, mpu).to_array();
            pose.camera_forward = b.transform_vector3(forward).normalize().to_array();
            pose.camera_up = b.transform_vector3(up).normalize().to_array();
            pose.camera_fov = fov;
        }
        self.pose = Some(pose);
        self.bones.clear();
        self.bones.extend(old.bones.iter().zip(&p.bones).map(|(&a, &b)| render_transform(a, b, t).to_cols_array()));
        if p.names != self.names {
            self.c_names = p.names.iter().map(|n| cstring(n)).collect();
            self.names.clone_from(&p.names);
        }
        self.state = cstring(&p.state);
        self.board_mode = p.board_mode;

        self.ground_air_stance_key =
            p.leading_foot_key;

        self.ground_air_stance_stable =
            old.leading_foot_key == p.leading_foot_key;
        self.animation.clone_from(&p.animation);
        self.animation_phase = if old.animation == p.animation { mix(old.animation_phase, p.animation_phase) } else { p.animation_phase };
        self.foot_support = std::array::from_fn(|i| mix(old.foot_support[i], p.foot_support[i]));
        self.grab_hands = p.grab_hands;
        self.grab_weight = mix(flag(old.board_mode.is_grab()), flag(p.board_mode.is_grab()));
        self.grab_hand_weight = std::array::from_fn(|i| mix(flag(old.grab_hands[i]), flag(p.grab_hands[i])));
        self.push_contact = std::array::from_fn(|i| mix(flag(old.push_contact == Some(i)), flag(p.push_contact == Some(i))));
        self.ground_plant = [0.0; 8];
        if let Some((side, point, normal, _)) = p.ground_plant.or(old.ground_plant) {
            let contact = |pose: &Pose| pose.ground_plant.filter(|(foot, _, _, _)| *foot == side).map_or(0.0, |p| p.3);
            self.ground_plant[side] = mix(contact(old), contact(p));
            self.ground_plant[2..5].copy_from_slice(&from_skate(point, mpu).to_array());
            self.ground_plant[5..8].copy_from_slice(&b.transform_vector3(normal).to_array());
        }
        Ok(())
    }
}

fn render_transform(a: Mat4, b: Mat4, t: f32) -> Mat4 {
    if t <= 0.0 { return a; }
    if t >= 1.0 { return b; }
    if a.determinant().abs() < 1e-6 || b.determinant().abs() < 1e-6 {
        return if t < 0.5 { a } else { b };
    }
    let (sa, qa, pa) = a.to_scale_rotation_translation();
    let (sb, qb, pb) = b.to_scale_rotation_translation();
    Mat4::from_scale_rotation_translation(sa.lerp(sb, t), qa.normalize().slerp(qb.normalize(), t), pa.lerp(pb, t))
}

impl Drop for SkSession {
    fn drop(&mut self) {
        drop(self.jobs.take());
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

/// Starts a session on Skate's "easy" physics: loads the converted Skate 3
/// data from `assets_dir` and builds the world from host-space collision.
/// Returns null on failure.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_session_new(
    assets_dir: *const c_char,
    triangles: *const f32,
    triangle_count: u32,
    rail_points: *const f32,
    rail_lengths: *const u32,
    rail_count: u32,
    meters_per_unit: f32,
) -> *mut SkSession {
    unsafe {
        create(assets_dir, triangles, triangle_count, rail_points, rail_lengths, rail_count, meters_per_unit, "easy".into())
    }
}

/// `sk_session_new` with a physics difficulty: "easy", "normal" (Skate 3's
/// default; also used for null) or "hardcore".
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_session_new_mode(
    assets_dir: *const c_char,
    triangles: *const f32,
    triangle_count: u32,
    rail_points: *const f32,
    rail_lengths: *const u32,
    rail_count: u32,
    meters_per_unit: f32,
    difficulty: *const c_char,
) -> *mut SkSession {
    let difficulty = if difficulty.is_null() {
        "normal".to_owned()
    } else {
        unsafe { CStr::from_ptr(difficulty) }.to_string_lossy().trim().to_ascii_lowercase()
    };
    unsafe {
        create(assets_dir, triangles, triangle_count, rail_points, rail_lengths, rail_count, meters_per_unit, difficulty)
    }
}

#[allow(clippy::too_many_arguments)]
unsafe fn create(
    assets_dir: *const c_char,
    triangles: *const f32,
    triangle_count: u32,
    rail_points: *const f32,
    rail_lengths: *const u32,
    rail_count: u32,
    meters_per_unit: f32,
    difficulty: String,
) -> *mut SkSession {
    install_panic_hook();
    let made = (|| -> Result<SkSession, String> {
        if !(meters_per_unit.is_finite() && meters_per_unit > 0.) {
            return Err("meters_per_unit must be a positive number".into());
        }
        let root = unsafe { path(assets_dir) }?;
        let rig_root = root.clone();
        let (tris, rails) = unsafe {
            collision(triangles, triangle_count, rail_points, rail_lengths, rail_count, meters_per_unit)
        }?;
        let (jobs, inbox) = mpsc::channel::<Job>();
        let (ready, started) = mpsc::sync_channel(1);
        let filter = Arc::new(AtomicU32::new(0));
        let worker_filter = filter.clone();
        let tow = Arc::new(Mutex::new(None));
        let character = Arc::new(Mutex::new(CharacterInput::default()));
        let worker_character = character.clone();
        let worker_tow = tow.clone();
        let thread = std::thread::Builder::new()
            .name("skate-engine".into())
            .stack_size(WORKER_STACK)
            .spawn(move || {
                let made = catch_unwind(AssertUnwindSafe(|| {
                    Session::with_difficulty(&root, tris, rails, [0.; 3], 0., &difficulty)
                }));
                match made {
                    Ok(Ok(mut session)) => {
                        session.set_push_speed(tuned("PUSH_SPEED", PUSH_SPEED));
                        session.set_push_power(tuned("PUSH_POWER", PUSH_POWER));
                        let _ = ready.send(Ok(()));
                        let transport = ControllerTransport::default();
                        let worker = Worker {
                            session,
                            transport,
                            accumulated: 0.,
                            pending: None,
                            world: SkWorldInfo::default(),
                            track: Tracker::default(),
                            meters_per_unit,
                            filter: worker_filter,
                            tow: worker_tow,
                            character: worker_character,
                        };
                        run(worker, inbox);
                    }
                    Ok(Err(e)) => {
                        let _ = ready.send(Err(e));
                    }
                    Err(_) => {
                        let _ = ready.send(Err(crashed()));
                    }
                }
            })
            .map_err(|e| format!("could not start the skate thread: {e}"))?;
        match started.recv().unwrap_or_else(|_| Err(crashed())) {
            Ok(()) => Ok(SkSession {
                jobs: Some(jobs),
                thread: Some(thread),
                meters_per_unit,
                generation: 0,
                root: rig_root,
                rig: None,
                ground_air_pose: [None, None],
                ground_air_stance_key: 0,
                ground_air_stance_stable: false,
                ground_air_last_slot: None,
                ground_air_blend: 0.0,
                ground_air_cache_checked: [false; 2],
                rig_debug: Vec::new(),
                board: None,
                board_shift: Mat4::IDENTITY,
                controller: -1,
                pose: None,
                bones: Vec::new(),
                names: Vec::new(),
                c_names: Vec::new(),
                state: CString::default(),
                board_mode: BoardPoseMode::Free,
                animation: None,
                animation_phase: 0.0,
                christ_extension: 0.0,
                christ_gesture_fit: [0.0; 2],
                push_arm_fit: 0.0,
                handcuffs_fit: 0.0,
                foot_support: [0.0; 2],
                grab_hands: [false;2],
                grab_weight: 0.0,
                grab_hand_weight: [0.0; 2],
                push_contact: [0.0; 2],
                ground_plant: [0.0; 8],
                replay_grips: [0.0; 14],
                replay_deck_joint: None,
                render_time: 0.0,
                contact_time: 0.0,
                contact_body_shift: Vec3::ZERO,
                objects: None,
                placed: Arc::default(),
                last_host: None,
                inflight: None,
                pending_dt: 0.,
                unreported: 0,
                latest: None,
                previous: None,
                fraction: None,
                unpublished: false,
                snapshot: Snapshot::default(),
                filter,
                tow,
                character,
            }),
            Err(e) => {
                let _ = thread.join();
                Err(e)
            }
        }
    })();
    report(made.map(|s| Box::into_raw(Box::new(s))), std::ptr::null_mut())
}

/// Stops the engine thread and frees the session. Null is ignored.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_session_free(session: *mut SkSession) {
    if !session.is_null() {
        drop(unsafe { Box::from_raw(session) });
    }
}

/// Optional: decodes the animation banks ahead of time so `sk_session_new`
/// is faster. Blocks until done; safe to call from a loading thread.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_preload(assets_dir: *const c_char) -> c_int {
    install_panic_hook();
    let done = (|| -> Result<c_int, String> {
        let root = unsafe { path(assets_dir) }?;
        std::thread::Builder::new()
            .name("skate-preload".into())
            .stack_size(WORKER_STACK)
            .spawn(move || Session::preload(&root))
            .map_err(|e| format!("could not start the preload thread: {e}"))?
            .join()
            .map_err(|_| crashed())??;
        Ok(0)
    })();
    report(done, -1)
}

/// Replaces the collision the skater rides and grinds, e.g. as the host
/// streams the world in around the player.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_install_collision(
    session: *mut SkSession,
    triangles: *const f32,
    triangle_count: u32,
    rail_points: *const f32,
    rail_lengths: *const u32,
    rail_count: u32,
) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let (tris, rails) = unsafe {
            collision(triangles, triangle_count, rail_points, rail_lengths, rail_count, s.meters_per_unit)
        }?;
        s.call(move |w| {
            let prepared = w.session.collision_builder().build(tris, rails)?;
            w.session.install_collision(prepared)
        })?;
        Ok(0)
    })();
    report(done, -1)
}

/// Builds the world the skater rides from host-space triangles (9 floats
/// each), with grind rails found in them, and installs it before returning.
/// Blocks while building; use when the skater needs ground right now.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_install_world(session: *mut SkSession, triangles: *const f32, triangle_count: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let host = Arc::new(unsafe { host_triangles(triangles, triangle_count) }?);
        s.last_host = Some(host.clone());
        let builder = s.call(|w| Ok(w.session.collision_builder()))?;
        s.generation += 1;
        let (generation, mpu, placed) = (s.generation, s.meters_per_unit, s.placed.clone());
        // Built on its own big-stack thread, like everything else Skate runs.
        let built = std::thread::Builder::new()
            .name("skate-world".into())
            .stack_size(WORKER_STACK)
            .spawn(move || prepare_world(builder, host, placed, mpu, generation))
            .map_err(|e| format!("could not start the world thread: {e}"))?
            .join()
            .map_err(|_| crashed())??;
        s.call(move |w| w.install(built))?;
        Ok(generation as c_int)
    })();
    report(done, -1)
}

/// `sk_install_world` on a background thread: returns at once with the
/// world's generation, and the first `sk_update`/`sk_step` after it finishes
/// installs it. A newer request replaces one still building.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_queue_world(session: *mut SkSession, triangles: *const f32, triangle_count: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let host = Arc::new(unsafe { host_triangles(triangles, triangle_count) }?);
        s.last_host = Some(host.clone());
        queue_world(s, host)
    })();
    report(done, -1)
}

/// Starts building a world on a background thread (see `sk_queue_world`).
fn queue_world(s: &mut SkSession, host: Arc<Vec<[[f32; 3]; 3]>>) -> Result<c_int, String> {
    let builder = s.call(|w| Ok(w.session.collision_builder()))?;
    s.generation += 1;
    let (generation, mpu, placed) = (s.generation, s.meters_per_unit, s.placed.clone());
    let (send, receive) = mpsc::sync_channel(1);
    std::thread::Builder::new()
        .name("skate-world".into())
        .stack_size(WORKER_STACK)
        .spawn(move || {
            let built = catch_unwind(AssertUnwindSafe(|| prepare_world(builder, host, placed, mpu, generation)))
                .unwrap_or_else(|_| Err(crashed()));
            let _ = send.send(built); // fails only if a newer request replaced this one
        })
        .map_err(|e| format!("could not start the world thread: {e}"))?;
    s.call(move |w| {
        w.pending = Some(receive);
        Ok(())
    })?;
    Ok(generation as c_int)
}

/// Loads the object dropper's objects from `dir` (Setup's skate-objects
/// folder). Returns how many kinds there are (their order is objects.txt's,
/// the `kind` of `SkObject`), or -1.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_objects_load(session: *mut SkSession, dir: *const c_char) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let library = objects::Library::load(&unsafe { path(dir) }?)?;
        let kinds = library.kinds.len() as c_int;
        s.objects = Some(Arc::new(library));
        Ok(kinds)
    })();
    report(done, -1)
}

/// One kind's collision triangles in model space (host axes and units, the
/// space `SkObject::transform` moves), 9 floats each, wound like the host
/// triangles `sk_install_world` takes. Writes at most `max` and returns how
/// many there are (call with `max` 0 to size `out`), or -1.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_objects_triangles(session: *mut SkSession, kind: u32, out: *mut f32, max: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let library = s.objects.as_ref().ok_or("no objects loaded (sk_objects_load)")?;
        let kind = library.kinds.get(kind as usize).ok_or("no such kind")?;
        let n = kind.triangles.len().min(max as usize);
        if n > 0 {
            if out.is_null() {
                return Err("out is null".into());
            }
            let out = unsafe { std::slice::from_raw_parts_mut(out, n * 9) };
            for (t, o) in kind.triangles.iter().zip(out.chunks_exact_mut(9)) {
                for (k, p) in t.points.iter().enumerate() {
                    o[k * 3..k * 3 + 3].copy_from_slice(&from_skate(Vec3::from_array(*p), s.meters_per_unit).to_array());
                }
            }
        }
        Ok(kind.triangles.len() as c_int)
    })();
    report(done, -1)
}

/// Replaces the placed objects with `objects` (0 clears them) and rebuilds
/// the current world with them on a background thread, like
/// `sk_queue_world`. Returns that world's generation (0 before any world was
/// built: the next one has them), or -1 (nothing changes then).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_objects_set(session: *mut SkSession, objects: *const objects::SkObject, count: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let list = unsafe { slice(objects, count as usize) }?;
        let placed = match (&s.objects, list.is_empty()) {
            (_, true) => objects::Placed::default(),
            (Some(library), false) => objects::Placed::new(library, list, s.meters_per_unit)?,
            (None, false) => return Err("no objects loaded (sk_objects_load)".into()),
        };
        s.placed = Arc::new(placed);
        match s.last_host.clone() {
            Some(host) => queue_world(s, host),
            None => Ok(0),
        }
    })();
    report(done, -1)
}

/// What the installed world holds: its generation (compare with what
/// `sk_install_world`/`sk_queue_world` returned), triangles, rails, failed
/// background builds so far, and how long it took to build.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_world_info(session: *mut SkSession, out: *mut SkWorldInfo) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let out = unsafe { out.as_mut() }.ok_or("out is null")?;
        *out = s.snapshot.world; // as of the last step or call
        Ok(0)
    })();
    report(done, -1)
}

/// Describes the host character's skeleton (parents before children) so
/// `sk_rig_pose` can fit it to the skater. `facing_yaw`: radians around the
/// host's up axis that turn the host model's forward onto the skater's (pi
/// for a model facing +Y, like San Andreas peds). Reads rig.json from the
/// converted data.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_rig_setup(session: *mut SkSession, bones: *const SkRigBone, count: u32, facing_yaw: f32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let given = unsafe { slice(bones, count as usize) }?;
        board_export::ensure(&s.root)?; // made from the player's own skater.glb on first use
        let file = s.root.join("rig.json");
        let data = std::fs::read(&file).map_err(|e| format!("cannot read {}: {e}", file.display()))?;
        let reference: Vec<ReferenceBone> =
            serde_json::from_slice(&data).map_err(|e| format!("{} is not a Skate rig: {e}", file.display()))?;
        let mut rig_bones = Vec::with_capacity(given.len());
        for (i, b) in given.iter().enumerate() {
            let index = |v: i32, what: &str| -> Result<Option<usize>, String> {
                match v {
                    -1 => Ok(None),
                    v if v >= 0 && (v as usize) < given.len() && (what == "child" || (v as usize) < i) => Ok(Some(v as usize)),
                    v => Err(format!("bone {i} has an invalid {what} {v}")),
                }
            };
            rig_bones.push(RigBone {
                skate: unsafe { optional_name(b.skate) },
                skate_child: unsafe { optional_name(b.skate_child) },
                parent: index(b.parent, "parent")?,
                child: index(b.child, "child")?,
                bind: Mat4::from_cols_array(&b.bind),
            });
        }
        let missing: Vec<&str> = rig_bones
            .iter()
            .flat_map(|b| [b.skate.as_deref(), b.skate_child.as_deref()])
            .flatten()
            .filter(|name| !reference.iter().any(|r| r.name == *name))
            .collect();
        if !missing.is_empty() {
            return Err(format!("rig.json has no bones named {}", missing.join(", ")));
        }
        let reference: std::collections::HashMap<String, Mat4> =
            reference.into_iter().map(|r| (r.name, Mat4::from_cols_array(&r.bind))).collect();
        let mpu = s.meters_per_unit;
        let skate_pos = |name: &str| reference.get(name).map(|m| from_skate(m.w_axis.truncate(), mpu));
        // The deepest host bone following a name (pelvis over root).
        let host_pos = |name: &str| {
            rig_bones.iter().rev().find(|b| b.skate.as_deref() == Some(name)).map(|b| b.bind.w_axis.truncate())
        };
        let host = body_frame(&host_pos).ok_or("the host skeleton has no hips, chest or feet to measure")?;
        let skate = body_frame(&skate_pos).ok_or("rig.json has no hips, chest or feet to measure")?;
        // NaN: the turn between the two skeletons' body frames, rather than an
        // assumption about how the host model is oriented.
        let facing = if facing_yaw.is_nan() {
            bevy::math::Quat::from_mat3(&(skate * host.transpose())).normalize()
        } else {
            bevy::math::Quat::from_rotation_z(facing_yaw)
        };
        let hips_height = |pos: &dyn Fn(&str) -> Option<Vec3>, up: Vec3| {
            Some((pos("HIPS")? - (pos("LEFTTOEBASE")? + pos("RIGHTTOEBASE")?) * 0.5).dot(up))
        };
        let height_ratio = hips_height(&host_pos, host.z_axis)
            .zip(hips_height(&skate_pos, skate.z_axis))
            .map(|(h, s)| (h / s).clamp(0.5, 2.0))
            .filter(|r| r.is_finite())
            .unwrap_or(1.0);
        // Arms: the host's bind directions and its elbow hinge. The hinge is
        // taken as the axis that swings the forearm toward the body's front,
        // which is how an elbow bends from a T- or A-pose.
        let mut arms = Vec::new();
        for side in ["LEFT", "RIGHT"] {
            let find = |name: String| rig_bones.iter().rposition(|b| b.skate.as_deref() == Some(name.as_str()));
            let (Some(upper), Some(fore), Some(hand)) =
                (find(format!("{side}ARM")), find(format!("{side}FOREARM")), find(format!("{side}HAND")))
            else {
                continue;
            };
            let at = |i: usize| rig_bones[i].bind.w_axis.truncate();
            let (Some(upper_dir), Some(fore_dir)) = ((at(fore) - at(upper)).try_normalize(), (at(hand) - at(fore)).try_normalize())
            else {
                continue;
            };
            let Some(hinge) = upper_dir.cross(host.y_axis).try_normalize() else { continue };
            let (upper_len, fore_len) = ((at(fore) - at(upper)).length(), (at(hand) - at(fore)).length());
            let skate_at = |part: &str| skate_pos(&format!("{side}{part}"));
            let skate_reach = skate_at("ARM")
                .zip(skate_at("FOREARM"))
                .zip(skate_at("HAND"))
                .map(|((s, e), w)| (e - s).length() + (w - e).length())
                .unwrap_or(upper_len + fore_len);
            let reach_ratio = ((upper_len + fore_len) / skate_reach).clamp(0.5, 2.0);
            let clavicle = rig_bones[upper].parent.filter(|&p| rig_bones[p].skate.is_some());
            let helper = (0..rig_bones.len())
                .find(|&i| i != upper && rig_bones[i].skate.is_none() && at(i).distance(at(upper)) < 0.01);
            let seat = Vec3::ZERO; // set below, once both hands are known
            arms.push(Arm { side, upper, fore, hand, clavicle, helper, seat, palm: Vec3::ZERO, upper_dir, fore_dir, hinge, upper_len, fore_len, reach_ratio });
        }
        // A carried board sits where the skater holds it, shifted to seat its
        // edge between the host's thumb and fingers: RIGHT_HAND_SEAT, found by
        // photographing CJ's right hand (tests/grip-tune.txt), in that hand's
        // own axes. The left hand gets its mirror image through the bind pose
        // in the measured body frame, as model-space axes may differ.
        const RIGHT_HAND_SEAT: Vec3 = Vec3::new(0.0, 0.040, 0.0); // metres; +Y is toward the palm
        // CJ's bind mesh puts the inner palm about 4.5 cm along the hand
        // from the wrist and 2 cm out from the hand axis.
        const RIGHT_PALM: Vec3 = Vec3::new(0.045, 0.020, 0.0);
        let rotation = |i: usize| bevy::math::Mat3::from_mat4(rig_bones[i].bind);
        let right = arms.iter().find(|a| a.side == "RIGHT").map(|a| a.hand);
        let across = host.x_axis;
        let mirror = bevy::math::Mat3::from_cols(Vec3::X - 2.0 * across * across.x,
            Vec3::Y - 2.0 * across * across.y, Vec3::Z - 2.0 * across * across.z);
        for arm in &mut arms {
            let hand_local = |offset| match (arm.side, right) {
                ("RIGHT", _) => offset,
                (_, Some(r)) => rotation(arm.hand).transpose() * (mirror * (rotation(r) * offset)),
                _ => offset,
            } / mpu;
            arm.seat = hand_local(RIGHT_HAND_SEAT);
            arm.palm = hand_local(RIGHT_PALM);
        }
        let chest = rig_bones.iter().rposition(|b| b.skate.as_deref() == Some("SPINE2"));
        let spine = rig_bones.iter().rposition(|b| b.skate.as_deref() == Some("SPINE"));
        let tuning = ArmTuning { elbow_follow: 0.5, clavicle_follow: 0.5 };
        s.rig = Some(Rig { bones: rig_bones, facing, height_ratio, bind_up: host.z_axis, arms, chest, spine, tuning, reference });
        s.ground_air_pose = [None, None];
        s.ground_air_cache_checked = [false; 2];
        s.ground_air_last_slot = None;
        s.ground_air_blend = 0.0;
        s.contact_body_shift=Vec3::ZERO;
        s.contact_time = s.render_time;
        Ok(given.len() as c_int)
    })();
    report(done, -1)
}

/// How the host's arms follow the skater, each 0..1: `elbow_follow` is how
/// far (times 90 degrees) an upper arm may roll round itself to point its
/// elbow like the skater's (0: never, the elbow keeps its natural bend);
/// `clavicle_follow` 0 keeps the shoulders on the chest, 1 moves them like
/// the skater's.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_rig_tuning(session: *mut SkSession, elbow_follow: f32, clavicle_follow: f32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let rig = s.rig.as_mut().ok_or("call sk_rig_setup first")?;
        let unit = |v: f32| if v.is_finite() { v.clamp(0.0, 1.0) } else { 0.5 };
        rig.tuning = ArmTuning { elbow_follow: unit(elbow_follow), clavicle_follow: unit(clavicle_follow) };
        Ok(0)
    })();
    report(done, -1)
}

/// The turn `sk_rig_setup` settled on, as a quaternion (x, y, z, w) in `out`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_rig_facing(session: *mut SkSession, out: *mut f32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let rig = s.rig.as_ref().ok_or("call sk_rig_setup first")?;
        if out.is_null() {
            return Err("out is null".into());
        }
        unsafe { std::slice::from_raw_parts_mut(out, 4) }.copy_from_slice(&rig.facing.to_array());
        Ok(0)
    })();
    report(done, -1)
}

/// The host skeleton posed like the skater: one world-space matrix (host
/// space, column-major, 16 floats) per `sk_rig_setup` bone, written to
/// `out`. Returns how many were written.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_rig_pose(session: *mut SkSession, out: *mut f32, count: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let rig = s.rig.as_ref().ok_or("call sk_rig_setup first")?;
        if s.pose.is_none() {
            return Err("no pose yet: call sk_activate first".into());
        }
        let n = rig.bones.len();
        if (count as usize) < n {
            return Err(format!("out holds {count} matrices; the rig has {n}"));
        }
        if out.is_null() {
            return Err("out is null".into());
        }
        let mpu = s.meters_per_unit;
        let b = basis();
        let convert = |m: Mat4| {
            let mut o = b * m * b.inverse();
            o.w_axis = from_skate(m.w_axis.truncate(), mpu).extend(1.);
            o
        };
        let bind_of = |name: &str| rig.reference.get(name).map(|m| convert(*m));
        let posed_of = |name: &str| {
            let k = s.names.iter().position(|n| n == name)?;
            Some(convert(Mat4::from_cols_array(s.bones.get(k)?)))
        };
        let turn = |host_from: Vec3, host_to: Vec3, skate_from: Vec3, skate_to: Vec3| {
            Some(
                bevy::math::Quat::from_rotation_arc(
                    (rig.facing * (host_to - host_from)).try_normalize()?,
                    (skate_to - skate_from).try_normalize()?,
                ) * rig.facing,
            )
        };
        // Each mapped bone takes the skater's rotation (the mashup's fit), but
        // sits at the host's own bone length from its parent, so a differently
        // proportioned body bends instead of stretching. The top of the mapped
        // chain sits where the skater's hips are, raised or lowered by the
        // leg-length ratio so the host's feet still reach the board.
        let mut fits: Vec<Option<Mat4>> = Vec::with_capacity(n);
        for bone in &rig.bones {
            let fitted = bone.skate.as_deref().and_then(|name| {
                let bind = bind_of(name)?;
                let posed = posed_of(name)?;
                let from = bone.bind.w_axis.truncate();
                let to = bind.w_axis.truncate();
                // Along its own segment; a terminal joint keeps its parent's
                // alignment so wrists and toes stay attached.
                let rotation = bone
                    .child
                    .zip(bone.skate_child.as_deref())
                    .and_then(|(c, sc)| turn(from, rig.bones[c].bind.w_axis.truncate(), to, bind_of(sc)?.w_axis.truncate()))
                    .or_else(|| {
                        let p = bone.parent?;
                        let parent_name = rig.bones[p].skate.as_deref()?;
                        turn(rig.bones[p].bind.w_axis.truncate(), from, bind_of(parent_name)?.w_axis.truncate(), to)
                    })
                    .unwrap_or(rig.facing);
                // Skate articulates several joints between the chest and head.
                // On CJ, drive his neck with their combined rotation so the jaw,
                // temples and scalp move together around the neck.
                if name == "NECK" {
                    let neck = Quat::from_mat4(&(posed * bind.inverse())).normalize();
                    let rotation = bind_of("HEAD").zip(posed_of("HEAD")).map_or(neck, |(head_bind, head)| {
                        let head = Quat::from_mat4(&(head * head_bind.inverse())).normalize();
                        neck.slerp(head, 0.62)
                    }) * rig.facing;
                    return Some(Mat4::from_quat(rotation));
                }
                let fit = Mat4::from_rotation_translation(rotation, to - rotation * from);
                Some(posed * bind.inverse() * fit)
            });
            fits.push(fitted);
        }
        // Opt-in investigation snapshots; normal rendering keeps no copies.
        let trace_path = std::env::var_os("SK_RIG_TRACE_FILE");
        let fitted_trace = trace_path.as_ref().map(|_| fits.clone());
        let diagnostic_stage = tuned("RIG_STAGE", 0.0) as i32;
        // Shins bend fully but twist around their own axis at most
        // MAX_LIMB_TWIST against the thigh: the host has no twist bones. The
        // rest shows at the ankle, because feet keep the skater's rotation.
        // (Arms are solved separately below.)
        const MAX_LIMB_TWIST: f32 = 0.35; // radians, about 20 degrees
        for i in 0..n {
            let bone = &rig.bones[i];
            let limb = bone.skate.as_deref().is_some_and(|s| s == "LEFTLEG" || s == "RIGHTLEG");
            let (Some(p), Some(skin)) = (bone.parent, fits[i]) else { continue };
            let Some(parent_skin) = fits[p] else { continue };
            if !limb {
                continue;
            }
            let rotation = bevy::math::Quat::from_mat4(&skin).normalize();
            let parent_rotation = bevy::math::Quat::from_mat4(&parent_skin).normalize();
            // The bone's own axis, posed: toward its child, or away from its parent.
            let along = match bone.child {
                Some(c) => rig.bones[c].bind.w_axis.truncate() - bone.bind.w_axis.truncate(),
                None => bone.bind.w_axis.truncate() - rig.bones[p].bind.w_axis.truncate(),
            };
            let Some(axis) = (rotation * along).try_normalize() else { continue };
            let relative = rotation * parent_rotation.inverse();
            let projected = Vec3::new(relative.x, relative.y, relative.z).dot(axis) * axis;
            let twist = bevy::math::Quat::from_xyzw(projected.x, projected.y, projected.z, relative.w);
            if twist.length_squared() < 1e-12 {
                continue;
            }
            let twist = twist.normalize();
            // `axis` is the POSED shin axis (world space), so the axial
            // twist acts on the left. Right-multiplying a twist expressed in
            // this frame also swings the shin, displacing the ankle and toe.
            let swing = twist.inverse() * relative;
            let (twist_axis, angle) = twist.to_axis_angle();
            let angle = if angle > std::f32::consts::PI { angle - 2.0 * std::f32::consts::PI } else { angle };
            let limited = bevy::math::Quat::from_axis_angle(twist_axis, angle.clamp(-MAX_LIMB_TWIST, MAX_LIMB_TWIST));
            fits[i] = Some(Mat4::from_quat(limited * swing * parent_rotation));
        }
        // Arms: two-bone IK onto the skater's wrist. The hand goes where the
        // skater's is (relative to the shoulder, scaled to the host's reach)
        // and the elbow points like the skater's, bending around the host's
        // own hinge. The wrist follows the source palm orientation. CJ has no
        // twist bones and his shoulders are a clavicle each, so two things a real
        // shoulder does are added: the clavicle lifts with an arm raised
        // above its bind height, and the upper arm rolls at most
        // MAX_ARM_TWIST * elbow_follow against the clavicle; past that the
        // elbow swings round the shoulder-to-wrist line instead (the hand
        // stays put). Otherwise the skin there collapses and stretches.
        const MAX_ARM_TWIST: f32 = std::f32::consts::FRAC_PI_2;
        let shoulder_lift = tuned("SHOULDER_LIFT", 0.3); // share of an arm's lift the clavicle takes...
        let lift_from = tuned("LIFT_FROM", 0.5); // ...once the arm is this far (radians) above its bind height
        let helper_share = tuned("HELPER", 0.5); // of the upper arm's turn, for a helper bone on the shoulder
        let quat = |m: &Mat4| Quat::from_mat4(m).normalize();
        let chest = rig.chest.and_then(|c| fits[c]).map(|m| quat(&m));
        // Cache the authored wrists before the IK and board contact passes.
        let skater_hands: Vec<Option<Quat>> = rig.arms.iter().map(|a| fits[a.hand].map(|m| quat(&m))).collect();
        // Shoulders ride partly on the chest rather than copying the skater's
        // whole clavicle motion.
        for arm in &rig.arms {
            if let (Some(c), Some(chest)) = (arm.clavicle, chest)
                && let Some(own) = fits[c]
            {
                fits[c] = Some(Mat4::from_quat(chest.slerp(quat(&own), rig.tuning.clavicle_follow)));
            }
        }
        // Per arm, in degrees: reached the end (1), roll before and after the
        // limit, the clavicle's lift, the arm's and its bind's angle from down;
        // then the board grip (0..1), board under the feet (0..1) and how far
        // (cm) a grabbing hand stays short of the board.
        const DEBUG: usize = 9;
        let mut debug = vec![0.0f32; rig.arms.len() * DEBUG];
        for d in debug.chunks_exact_mut(DEBUG) {d[7]=if s.board_mode==BoardPoseMode::Riding || s.board_mode.is_grab() {1.0}else{0.0};}
        // One arm onto `reach` (from its shoulder, host axes). `first`: the
        // first solve, which may still lift the clavicle.
        let gesturing = s.snapshot.character.is_some();
        let torso_axes = (|| {
            let pos = |n| posed_of(n).map(|m| m.w_axis.truncate());
            let up = (pos("SPINE2")? - pos("HIPS")?).try_normalize()?;
            let across = pos("RIGHTARM")? - pos("LEFTARM")?;
            let right = (across - up * across.dot(up)).try_normalize()?;
            Some((right, up.cross(right).try_normalize()?))
        })();
        let compact = tuned("ARM_COMPACT", 1.0).clamp(0.0, 1.0);
        let solve_arm = |arm: &Arm, reach: Vec3, first: bool, authored_hand: Option<Quat>,
                         fits: &mut [Option<Mat4>], debug: &mut [f32]| -> Option<()> {
            let clavicle = arm.clavicle.and_then(|c| fits[c]).map(|m| quat(&m));
            let joint = |part: &str| posed_of(&format!("{}{part}", arm.side)).map(|m| m.w_axis.truncate());
            let (shoulder, elbow) = (joint("ARM")?, joint("FOREARM")?);
            let (mut reach, mut elbow_reach) = (reach, elbow - shoulder);
            // Bounded CJ silhouette fitting in the animated torso frame.
            // Keep the native timing, wrist articulation and limb lengths;
            // reduce outward push elbows and excessive rear Handcuffs reach.
            // Contact re-solves remain authoritative and bypass this fitting.
            if first && let Some((right, front)) = torso_axes {
                let push = s.push_arm_fit * compact;
                let cuffs = s.handcuffs_fit * compact;
                let side = if arm.side == "RIGHT" { 1.0 } else { -1.0 };
                let lateral = elbow_reach.dot(right);
                let outward = if lateral * side > 0.0 { lateral } else { 0.0 };
                let rear = elbow_reach.dot(front).min(0.0);
                let compact_elbow = elbow_reach - right * (outward * 0.65 * push) - front * (rear * 0.20 * push);
                if let (Some(from), Some(to)) = (elbow_reach.try_normalize(), compact_elbow.try_normalize()) {
                    // Move the whole push arm around its shoulder so the
                    // authored elbow bend survives the narrower arm swing.
                    let turn = Quat::from_rotation_arc(from,to);
                    reach = turn * reach;
                    elbow_reach = turn * elbow_reach;
                }
                let fit = |v: Vec3, elbow: bool| {
                    let lateral = v.dot(right);
                    let rear = v.dot(front).min(0.0);
                    let outward = if lateral * side > 0.0 { lateral } else { 0.0 };
                    let lateral_share = if elbow { 0.25 * cuffs } else { 0.0 };
                    let rear_limit = (rear + 0.035 / mpu).min(0.0);
                    let rear_share = if elbow {
                        0.25 * cuffs
                    } else {
                        0.0
                    };
                    let push_rear = if elbow { push * 0.50 } else { push * 0.93 };
                    v - right * (outward * lateral_share.min(0.65)) - front * (rear * rear_share.min(0.45) + rear_limit * push_rear)
                };
                reach = fit(reach, false);
                elbow_reach = fit(elbow_reach, true);
            }
            let toward = reach.try_normalize()?;
            let off_line = |v: Vec3| (v - toward * v.dot(toward)).try_normalize();
            let (a, b) = (arm.upper_len, arm.fore_len);
            let d = reach.length().clamp((a - b).abs() + 1e-3, a + b - 1e-3);
            let along = (a * a - b * b + d * d) / (2.0 * d);
            let out = (a * a - along * along).max(0.0).sqrt();
            // The arm with its elbow off the shoulder-wrist line along `pole`:
            // upper arm and forearm directions, and the elbow hinge.
            let place = |pole: Vec3| {
                let elbow_at = toward * along + pole * out;
                Some((elbow_at.try_normalize()?, (toward * d - elbow_at).try_normalize()?, pole.cross(toward).try_normalize()?))
            };
            let frame = |dir: Vec3, axis: Vec3| {
                let axis = (axis - dir * axis.dot(dir)).try_normalize()?;
                Some(bevy::math::Mat3::from_cols(dir, axis, dir.cross(axis)))
            };
            let solve = |bind_dir: Vec3, dir: Vec3, hinge: Vec3| Some(frame(dir, hinge)? * frame(bind_dir, arm.hinge)?.transpose());
            let reference = clavicle.or(chest).unwrap_or(rig.facing);
            let pole = off_line(elbow_reach).or_else(|| off_line(reference * arm.upper_dir.cross(arm.hinge)))?;
            let (first_up, _, _) = place(pole)?;
            // The clavicle lifts toward an arm raised above its bind height.
            let reference = match (arm.clavicle, clavicle, chest) {
                (Some(c), Some(own), Some(chest)) if first => {
                    let down = chest * -rig.bind_up;
                    let bind_up = own * arm.upper_dir;
                    let lift = first_up.angle_between(down) - bind_up.angle_between(down) - lift_from;
                    debug[3] = (shoulder_lift * lift.max(0.0)).to_degrees();
                    debug[4] = first_up.angle_between(down).to_degrees();
                    debug[5] = bind_up.angle_between(down).to_degrees();
                    match bind_up.cross(first_up).try_normalize() {
                        Some(axis) if lift > 0.0 => {
                            let lifted = Quat::from_axis_angle(axis, shoulder_lift * lift) * own;
                            fits[c] = Some(Mat4::from_quat(lifted));
                            lifted
                        }
                        _ => own,
                    }
                }
                _ => reference,
            };
            // How far the upper arm rolls round itself against `reference`,
            // beyond the plain swing from its bind direction.
            let twist = |pole: Vec3| -> Option<f32> {
                let (up, _, hinge) = place(pole)?;
                let rolled = Quat::from_mat3(&solve(arm.upper_dir, up, hinge)?).normalize() * reference.inverse();
                let roll = rolled * Quat::from_rotation_arc((reference * arm.upper_dir).normalize(), up).inverse();
                let roll = if roll.w < 0.0 { -roll } else { roll };
                Some(2.0 * Vec3::new(roll.x, roll.y, roll.z).dot(up).atan2(roll.w))
            };
            // Keep more of the source elbow plane during intentional poses.
            // Board contact and ordinary riding still use the base limits.
            let follow = if gesturing { (rig.tuning.elbow_follow * 1.5).min(1.0) } else { rig.tuning.elbow_follow };
            let limit = MAX_ARM_TWIST * follow;
            let turned = |angle: f32| Quat::from_axis_angle(toward, angle) * pole;
            let mut angle = 0.0;
            debug[1] = twist(pole).unwrap_or(f32::NAN).to_degrees();
            for _ in 0..4 {
                if diagnostic_stage == 2 { break; } // compare IK before roll restriction
                let Some(now) = twist(turned(angle)) else { break };
                let wanted = now.clamp(-limit, limit);
                if (now - wanted).abs() < 1e-3 {
                    break;
                }
                const H: f32 = 0.01;
                let (Some(ahead), Some(behind)) = (twist(turned(angle + H)), twist(turned(angle - H))) else { break };
                let slope = (ahead - behind) / (2.0 * H);
                if slope.abs() < 0.05 {
                    break;
                }
                angle += ((wanted - now) / slope).clamp(-1.0, 1.0);
            }
            let (up, fore, hinge) = place(turned(angle))?;
            let (upper, forearm) = (solve(arm.upper_dir, up, hinge)?, solve(arm.fore_dir, fore, hinge)?);
            fits[arm.upper] = Some(Mat4::from_mat3(upper));
            let forearm = Quat::from_mat3(&forearm).normalize();
            let (forearm, mut hand) = match (authored_hand, joint("HAND").and_then(|wrist| (wrist - elbow).try_normalize())) {
                (Some(hand), Some(skate_axis)) => retarget_wrist(forearm, fore, skate_axis, hand),
                _ => (forearm, forearm),
            };
            if first && s.push_arm_fit > 0.0 && let Some((right, _)) = torso_axes {
                let inward = if arm.side == "RIGHT" { -right } else { right };
                let fingers = (fore + inward * 0.12).normalize_or(fore);
                if let Some(palm) = (inward - fingers * inward.dot(fingers)).try_normalize() {
                    let neutral = Quat::from_mat3(&bevy::math::Mat3::from_cols(fingers, palm, fingers.cross(palm)));
                    let neutral = neutral * quat(&rig.bones[arm.hand].bind).inverse();
                    let w = s.push_arm_fit;
                    hand = hand.slerp(neutral, w * w * (3.0 - 2.0 * w));
                }
            }
            fits[arm.fore] = Some(Mat4::from_quat(forearm));
            fits[arm.hand] = Some(Mat4::from_quat(hand));
            if let Some(h) = arm.helper {
                let upper = Quat::from_mat3(&upper).normalize();
                // Deltoid vertices must follow the humerus's swing. Sharing
                // the entire rotation with the clavicle also halves that swing,
                // leaving the shoulder surface behind during backward extension.
                // After swinging both frames onto `up`, their remaining difference
                // is axial twist; share only that component with the upper arm.
                let swing = Quat::from_rotation_arc((reference * arm.upper_dir).normalize(), up);
                let swing_reference = swing * reference;
                let base = reference.slerp(swing_reference, tuned("HELPER_SWING", 1.0).clamp(0.0, 1.0));
                let turn = base.slerp(upper, helper_share);
                fits[h] = Some(Mat4::from_quat(turn));
            }
            debug[0] = 1.0;
            debug[2] = twist(turned(angle)).unwrap_or(f32::NAN).to_degrees();
            Some(())
        };
        let wrist_of = |arm: &Arm| posed_of(&format!("{}HAND", arm.side)).map(|m| m.w_axis.truncate());
        for (k, (arm, debug)) in rig.arms.iter().zip(debug.chunks_exact_mut(DEBUG)).enumerate() {
            let shoulder = posed_of(&format!("{}ARM", arm.side)).map(|m| m.w_axis.truncate());
            if let (Some(shoulder), Some(wrist)) = (shoulder, wrist_of(arm)) {
                if diagnostic_stage != 1 {
                    solve_arm(arm, (wrist - shoulder) * arm.reach_ratio, true, skater_hands[k], &mut fits, debug);
                }
            }
        }
        let place_all = |fits: &[Option<Mat4>]| -> Vec<Mat4> {
            let mut world: Vec<Mat4> = Vec::with_capacity(n);
            let mut follows: Vec<bool> = Vec::with_capacity(n); // the bone or an ancestor follows the skater
            for (i, bone) in rig.bones.iter().enumerate() {
                let fitted = fits[i];
                let local = match bone.parent {
                    Some(p) => rig.bones[p].bind.inverse() * bone.bind,
                    None => bone.bind,
                };
                let along_parent = bone.parent.filter(|&p| follows[p]).map(|p| world[p] * local);
                let placed = match (fitted, along_parent) {
                    (Some(skin), Some(chain)) => {
                        let posed = skin * bone.bind;
                        Mat4::from_cols(posed.x_axis, posed.y_axis, posed.z_axis, chain.w_axis)
                    }
                    (Some(skin), None) => {
                        let mut posed = skin * bone.bind;
                        posed.w_axis.z *= rig.height_ratio; // animation space: z up from the board
                        posed
                    }
                    (None, _) => bone.parent.map_or(bone.bind, |p| world[p] * local),
                };
                follows.push(fitted.is_some() || bone.parent.is_some_and(|p| follows[p]));
                world.push(placed);
            }
            world
        };
        let mut world = place_all(&fits);
        // Coordinated two-hand Handcuffs fitting.
        if s.handcuffs_fit > 0.0
            && s.board_mode == BoardPoseMode::Riding
            && diagnostic_stage != 1
            && let (
                Some(left),
                Some(right_arm),
                Some(hips_index),
                Some((right, front))
            ) = (
                rig.arms.iter().position(|a| a.side == "LEFT"),
                rig.arms.iter().position(|a| a.side == "RIGHT"),
                rig.bones.iter().position(
                    |b| b.skate.as_deref() == Some("HIPS")
                ),
                torso_axes
            )
        {
            let a = &rig.arms[left];
            let b = &rig.arms[right_arm];

            let hips =
                world[hips_index].w_axis.truncate();

            let left_palm =
                world[a.hand].transform_point3(a.palm);

            let right_palm =
                world[b.hand].transform_point3(b.palm);

            let center =
                (left_palm + right_palm) * 0.5;

            // Wait until the authored hands move behind
            // the torso; preserve the native entrance.
            let rear_distance = (
                (hips - left_palm).dot(front)
                    .min((hips - right_palm).dot(front))
            ) * mpu;

            let gate =
                ((rear_distance - 0.03) / 0.09)
                    .clamp(0.0, 1.0);

            let gate = gate * gate * (3.0 - 2.0 * gate);

            let fit = s.handcuffs_fit * compact;

            let weight =
                fit * fit * (3.0 - 2.0 * fit) * gate;

            let rear = (
                (hips - center).dot(front) * mpu
            ).clamp(0.16, 0.26) / mpu;

            let target_center =
                center
                - right * (center - hips).dot(right)
                + front * (
                    (hips - center).dot(front) - rear
                );

            let spacing = tuned(
                "HANDCUFFS_SPACING_CM", 9.0
            ).clamp(5.0, 16.0) * 0.01 / mpu;

            for (k, direction) in [
                (left, -1.0_f32),
                (right_arm, 1.0_f32)
            ] {
                let arm = &rig.arms[k];

                let wrist =
                    world[arm.hand].w_axis.truncate();

                let shoulder =
                    world[arm.upper].w_axis.truncate();

                let palm_offset =
                    world[arm.hand].transform_vector3(arm.palm);

                let target =
                    target_center
                    + right * (direction * spacing * 0.5)
                    - palm_offset;

                let target = wrist.lerp(target, weight);

                if weight > 0.0001 {
                    solve_arm(
                        arm,
                        target - shoulder,
                        false,
                        skater_hands[k],
                        &mut fits,
                        &mut debug[k * DEBUG..(k + 1) * DEBUG]
                    );
                }
            }

            world = place_all(&fits);
        }

        let initial_trace = trace_path.as_ref().map(|_| world.clone());
        // Use native hand events and the animated deck to fit CJ's grip.
        const GRIP_NEAR: f32 = 0.10;
        const GRIP_FAR: f32 = 0.20;
        const FEET_NEAR: f32 = 0.15;
        const FEET_FAR: f32 = 0.35;
        let fade = |d: f32, near: f32, far: f32| {
            let t = ((d * mpu - near) / (far - near)).clamp(0.0, 1.0);
            1.0 - t * t * (3.0 - 2.0 * t)
        };
        let mut board_shift = Mat4::IDENTITY;
        let elapsed = (s.render_time - s.contact_time).max(0.0) as f32;
        let previous = if s.render_time < s.contact_time { Vec3::ZERO } else { s.contact_body_shift };
        // Budget contact-induced knee flexion separately from the authored
        // crouch. Already deeper clips retain their original flexion; reaching
        // must not fold them further while ankle IK keeps both feet fixed.
        const CONTACT_KNEE_BEND: f32 = 150.0_f32.to_radians();
        let ground_extra_knee = tuned(
            "GROUND_GRAB_EXTRA_KNEE_DEG", 180.0
        ).clamp(0.0, 180.0).to_radians();

        let lateral_cm = tuned(
            "GROUND_DOUBLE_LATERAL_CM", 5.0
        ).clamp(0.0, 100.0);

        let double_held =
            s.board_mode == BoardPoseMode::GroundGrab
            && s.animation.as_deref() == Some("BLEND_DBLGRAB");

        let ground_double_side = if double_held && lateral_cm < 100.0 {
            s.names.iter()
                .position(|n| n == "SKATEBOARD_ROOT")
                .and_then(|i| s.bones.get(i))
                .and_then(|m| {
                    basis().transform_vector3(
                        Mat4::from_cols_array(m).x_axis.truncate()
                    ).try_normalize()
                })
        } else {
            None
        };

        let max_lateral = lateral_cm * 0.01 / mpu;

        let cap_double_side = |target: Vec3| {
            if let Some(side) = ground_double_side {
                let lateral = target.dot(side);
                target + side * (
                    lateral.clamp(-max_lateral, max_lateral)
                    - lateral
                )
            } else {
                target
            }
        };

        let supported_body = |mut target: Vec3| {
            target = cap_double_side(target);
            let mut constraints = Vec::new();
            for (side, weight) in ["LEFT", "RIGHT"].into_iter().zip(s.foot_support) {
                if weight <= 0.01 { continue; }
                let find = |suffix: &str| rig.bones.iter().rposition(|b| b.skate.as_deref() == Some(format!("{side}{suffix}").as_str()));
                let (Some(hip), Some(knee), Some(ankle)) = (find("UPLEG"), find("LEG"), find("FOOT")) else { continue; };
                let delta = world[ankle].w_axis.truncate() - world[hip].w_axis.truncate();
                let thigh = world[knee].w_axis.truncate() - world[hip].w_axis.truncate();
                let calf = world[ankle].w_axis.truncate() - world[knee].w_axis.truncate();
                let authored_bend = thigh.angle_between(calf);
                let knee_budget = if s.board_mode == BoardPoseMode::GroundGrab
                    && authored_bend.is_finite() {
                    CONTACT_KNEE_BEND.min(
                        authored_bend + ground_extra_knee
                    )
                } else {
                    CONTACT_KNEE_BEND
                };
                let minimum = (thigh.length_squared() + calf.length_squared()
                    + 2.0 * thigh.length() * calf.length() * knee_budget.cos()).sqrt().min(delta.length());
                constraints.push((delta, minimum, weight));
            }
            // Project out of each leg's folded region, retaining sideways
            // reach instead of discarding the entire correction.
            for _ in 0..8 {
                for &(delta, minimum, weight) in &constraints {
                    let leg = delta - target * weight;
                    if leg.length() < minimum {
                        target = (delta - leg.normalize_or(delta.normalize_or(Vec3::Z)) * minimum) / weight;
                        target = cap_double_side(target);
                    }
                }
            }
            if constraints.iter().any(|&(delta, minimum, weight)| (delta-target*weight).length() < minimum-1e-6/mpu) { Vec3::ZERO } else { target }
        };
        let filter_body=|target:Vec3| {
            let target = supported_body(target);
            supported_body(previous+(target-previous).clamp_length_max(0.04*elapsed/mpu))
        };
        let grabbing = s.grab_weight > 0.0;
        let carrying = s.board_mode == BoardPoseMode::Carrying;
        let mut body_shift = if grabbing || s.board_mode == BoardPoseMode::Free { Vec3::ZERO } else { filter_body(Vec3::ZERO) };
        let mut grip_targets = vec![None;rig.arms.len()];
        let mut grip_weights = vec![0.0;rig.arms.len()];
        let mut grip_orientations = skater_hands.clone();
        let mut replay_grips = [0.0; 14];
        let mut replay_deck_joint = None;
        let mut free_board = 0.0;
        if (grabbing || carrying)
            && let Some(board) = s.board.as_ref()
        {
            let raw = board_points_unscaled(board,&s.names,&s.bones,mpu)?;
            let visual = board_visual_transform(board,&s.names,&s.bones,mpu)?;
            let clip = s.animation.as_deref().unwrap_or("");
            // Native hand flags can persist through an exit clip. Release the
            // render grip over that clip's actual playback phase, so fingers,
            // arm fitting and replay contacts let go with the body correction.
            let release = if clip.ends_with("_OUT") { 1.0 - s.animation_phase } else { 1.0 };
            let double_grab = clip.contains("BLEND_DBL") || clip.contains("GR_GRAB_N_DBL");
            let double_hold = double_grab && !clip.ends_with("_INTO") && !clip.ends_with("_OUT");
            let board_root = s.names.iter().position(|name| name == "SKATEBOARD_ROOT")
                .and_then(|i| s.bones.get(i)).map(Mat4::from_cols_array);
            let reach = |p: Vec3| raw.iter().map(|(q, _)| visual.transform_point3(*q).distance_squared(p)).fold(f32::INFINITY, f32::min).sqrt();
            let native_wrists: Vec<_> = rig.arms.iter().map(wrist_of).collect();
            let rails = if double_grab && let (Some(root), [Some(left), Some(right)]) = (board_root, native_wrists.as_slice()) {
                let across = basis().transform_vector3(root.x_axis.truncate()).normalize_or(Vec3::X);
                let left_rail = if (*left - *right).dot(across) >= 0.0 { across } else { -across };
                Some((from_skate(root.w_axis.truncate(), mpu), [left_rail, -left_rail]))
            } else { None };
            let native_contacts: Vec<_> = native_wrists.iter().map(|w| w.and_then(|w| closest_deck_point(board,&raw,w))).collect();
            let grips: Vec<_> = native_wrists.iter().zip(&native_contacts).enumerate().map(|(k,(w,c))| match (w,c) {
                (Some(w),Some(c)) => {
                    let distance = w.distance(*c);
                    let proximity = fade(distance, GRIP_NEAR, GRIP_FAR);
                    if carrying { return proximity; }
                    // Authored hand events allow a wider capture band. Keep proximity
                    // for clips such as Superman which publish no hand events.
                    let side = usize::from(rig.arms[k].side == "RIGHT");
                    let authored = s.grab_hand_weight[side];
                    let any_authored = s.grab_hand_weight[0].max(s.grab_hand_weight[1]);
                    if double_hold { return s.grab_weight * release; }
                    if double_grab && !clip.ends_with("_OUT") { return s.grab_weight * fade(distance, 0.17, 0.28); }
                    let contact = fade(distance, 0.14, 0.24);
                    s.grab_weight * release * (authored * contact + (1.0 - any_authored) * proximity)
                }
                _ => 0.0,
            }).collect();
            let contacts: Vec<_> = native_contacts.iter().zip(&native_wrists).enumerate().map(|(k, (&contact, &wrist))| {
                let rail = rails.map(|(origin, sides)| (origin, sides[k], 0.06 / mpu));
                let edge = wrist.filter(|_| !carrying).and_then(|mut p| {
                    if let (Some((origin, _, _)), Some(root)) = (rail, board_root) {
                        let along = basis().transform_vector3(root.z_axis.truncate()).normalize();
                        let position = (p - origin).dot(along);
                        // Keep the double grip between the shoes and trucks where
                        // CJ can hold the rails clear of his shoes and knees.
                        p += along * (position.clamp(-0.15 / mpu, 0.15 / mpu) - position);
                    }
                    closest_deck_rim(board, &raw, p, rail)
                });
                edge.or(contact).map(|p| visual.transform_point3(p))
            }).collect();
            if let Some((_, sides)) = rails {
                for (k, arm) in rig.arms.iter().enumerate() {
                    if let Some(authored) = skater_hands[k] {
                        let palm_normal = authored * rig.bones[arm.hand].bind.y_axis.truncate();
                        let turn = Quat::from_rotation_arc(palm_normal.normalize(), -sides[k]);
                        grip_orientations[k] = Some(Quat::IDENTITY.slerp(turn, 0.80) * authored);
                    }
                }
            }
            if grabbing && !carrying && let Some(root) = board_root
                && let Some((joint, (_, to_joint))) = board.joints.iter().enumerate().find(|(_, (name, _))| name == "SKATEBOARD_ROOT")
            {
                let to_bind = (visual * Mat4::from_scale(Vec3::splat(1.0 / mpu)) * basis() * root * *to_joint).inverse();
                replay_deck_joint = Some(joint);
                for (k, arm) in rig.arms.iter().enumerate() {
                    let side = usize::from(arm.side == "RIGHT");
                    if let Some(contact) = contacts[k] {
                        let data = &mut replay_grips[side * 7..][..7];
                        data[0] = grips[k];
                        data[1..4].copy_from_slice(&to_bind.transform_point3(contact).to_array());
                        data[4..7].copy_from_slice(&arm.palm.to_array());
                    }
                }
            }
            let wrists: Vec<_> = rig.arms.iter().enumerate().map(|(k,arm)| contacts[k].map(|c| {
                let hand = Mat4::from_quat(grip_orientations[k].unwrap_or(rig.facing))*rig.bones[arm.hand].bind;
                c-hand.transform_vector3(arm.palm)
            })).collect();
            grip_targets.clone_from(&contacts);
            grip_weights.clone_from(&grips);
            if grabbing && !carrying {
                let grounded = s.board_mode == BoardPoseMode::GroundGrab;
                let feet = ["LEFTFOOT", "RIGHTFOOT", "LEFTTOEBASE", "RIGHTTOEBASE"]
                    .iter()
                    .filter_map(|f| posed_of(f).map(|m| reach(m.w_axis.truncate())))
                    .fold(f32::INFINITY, f32::min);
                let feet_clear = 1.0 - fade(feet, FEET_NEAR, FEET_FAR);
                let support = s.foot_support[0].max(s.foot_support[1]);
                free_board = if grounded { 0.0 } else { 1.0 - support * (1.0 - feet_clear) };
                // Bring the rendered rider within reach of the authored grip points.
                // Project onto both arms\x27 reachable regions for a two-handed grab.
                for _ in 0..if grounded { 24 } else { 4 } {
                    for (k, arm) in rig.arms.iter().enumerate() {
                        let Some(wrist) = wrists[k].filter(|_| grips[k] > 0.01) else { continue };
                        let shoulder = world[arm.upper].w_axis.truncate() + body_shift;
                        let delta = wrist - shoulder;
                        let max_reach = arm.upper_len + arm.fore_len - 0.003 / mpu;
                        body_shift += (delta - delta.clamp_length_max(max_reach)) * grips[k];
                    }
                    // A grounded board stays supported. Fit the rider's
                    // translation jointly to arms and legs instead of throwing
                    // away horizontal reach and compensating with torso tilt.
                    if grounded { body_shift = supported_body(body_shift); }
                }
                body_shift = body_shift.clamp_length_max(if grounded { 0.30 } else { 0.25 } / mpu)
                    * if grounded { 1.0 } else { feet_clear };
                if !grounded && free_board<0.99 {
                    // CJ's longer torso can leave a supported double grab
                    // out of reach. Lower the hips, then replant the native
                    // supported feet below, rather than stretching the arms.
                    let mut drop=0.0_f32;
                    for (k,arm) in rig.arms.iter().enumerate() {
                        let side = usize::from(arm.side == "RIGHT");
                        let anticipation = if clip.ends_with("_OUT") { grips[k] } else { grips[k].max(s.grab_hand_weight[side] * s.grab_weight) };
                        let Some(wrist) = wrists[k].filter(|_| anticipation > 0.01) else { continue; };
                        let delta=wrist-world[arm.upper].w_axis.truncate();
                        let reach=arm.upper_len+arm.fore_len-0.002/mpu;
                        let horizontal=Vec3::new(delta.x,delta.y,0.0).length_squared();
                        let required=-delta.z-(reach*reach-horizontal).max(0.0).sqrt();
                        drop = drop.max(required.max(0.0) * anticipation);
                    }
                    body_shift.z-=drop.min(0.30/mpu)*(1.0-free_board);
                }
                // Exit clips release the reach correction. Native hand flags
                // may linger into the catch; treating them as fresh reach
                // anticipation keeps lowering CJ after the hand has let go.
                // Fade before the lifted foot regains support instead.
                if clip.ends_with("_OUT") { body_shift = Vec3::ZERO; }
                body_shift=filter_body(body_shift);
            }
            // Lean for whichever grip still needs reach. In a two-hand hold,
            // equal grip weights do not imply equal shoulder-to-deck distances.
            if !carrying && s.board_mode != BoardPoseMode::GroundGrab && let Some(spine) = rig.spine {
                const MAX_LEAN: f32 = 0.65;
                let pivot = world[spine].w_axis.truncate();
                let mut lean = Vec3::ZERO;
                for (k, arm) in rig.arms.iter().enumerate() {
                    let Some(wrist) = wrists[k].filter(|_| grips[k] > 0.01) else { continue; };
                    let (to_shoulder, to_wrist) = (world[arm.upper].w_axis.truncate() - pivot, wrist - body_shift - pivot);
                    let arm_reach = (arm.upper_len + arm.fore_len) * 0.98;
                    let (ls, lw) = (to_shoulder.length(), to_wrist.length());
                    if (to_wrist - to_shoulder).length() <= arm_reach || ls <= 1e-3 || lw <= 1e-3 { continue; }
                    let Some(axis) = to_shoulder.cross(to_wrist).try_normalize() else { continue; };
                    let apart = to_shoulder.angle_between(to_wrist);
                    let wanted = ((lw * lw + ls * ls - arm_reach * arm_reach) / (2.0 * lw * ls)).clamp(-1.0, 1.0).acos();
                    lean += axis * (apart - wanted).clamp(0.0, MAX_LEAN) * grips[k];
                }
                if lean.length_squared() > 1e-10 {
                    let turn = Mat4::from_quat(Quat::from_scaled_axis(lean.clamp_length_max(MAX_LEAN)));
                    for (i, fit) in fits.iter_mut().enumerate() {
                        if rig.below(i, spine)
                            && let Some(m) = fit
                        {
                            *m = turn * *m;
                        }
                    }
                    world = place_all(&fits);
                }
            }
            let mut again = false;
            for (k, arm) in rig.arms.iter().enumerate() {
                let debug = &mut debug[k * DEBUG..(k + 1) * DEBUG];
                debug[6] = grips[k];
                debug[7] = if carrying { 0.0 } else { 1.0 };
                let grab = grips[k];
                let Some(wrist) = wrists[k].filter(|_| !carrying && grab > 0.01) else { continue };
                let target = world[arm.hand].w_axis.truncate().lerp(wrist - body_shift, grab);
                if solve_arm(arm, target - world[arm.upper].w_axis.truncate(), false, grip_orientations[k], &mut fits, debug).is_some() {
                    if let (Some(skater), Some(own)) = (grip_orientations[k], fits[arm.hand]) {
                        fits[arm.hand] = Some(Mat4::from_quat(quat(&own).slerp(skater, grab)));
                    }
                    again = true;
                }
            }
            if again {
                world = place_all(&fits);
            }
            for (k, arm) in rig.arms.iter().enumerate() {
                let reached = world[arm.hand].w_axis.truncate() + body_shift;
                if let Some(wrist) = wrists[k].filter(|_| !carrying && grips[k] > 0.01) {
                    debug[k * DEBUG + 8] = reached.distance(wrist) * mpu * 100.0;
                }
            }
            let carry = rig
                .arms
                .iter()
                .enumerate()
                .map(|(k, arm)| (k, arm, grips[k]))
                .max_by(|a, b| a.2.total_cmp(&b.2));
            if let Some((k, arm, weight)) = carry.filter(|c| carrying && c.2 > 0.01)
                && let (Some(contact), Some(skater), Some(own)) = (contacts[k], skater_hands[k], fits[arm.hand])
            {
                let hand = world[arm.hand];
                // GRIP_* (centimetres) nudge it further, for test runs.
                let seat = arm.seat + Vec3::new(tuned("GRIP_X", 0.0), tuned("GRIP_Y", 0.0), tuned("GRIP_Z", 0.0)) * 0.01 / mpu;
                let roll = Quat::from_axis_angle(hand.x_axis.truncate().normalize_or(Vec3::X), tuned("GRIP_ROLL", 0.0).to_radians());
                let turn = Quat::IDENTITY.slerp(roll * quat(&own) * skater.inverse(), weight);
                let to = contact.lerp(hand.w_axis.truncate() + body_shift + hand.transform_vector3(seat),weight);
                board_shift = Mat4::from_translation(to) * Mat4::from_quat(turn) * Mat4::from_translation(-contact);
            }
        }
        // Christ Air's cruciform hold: straighten the rendered elbows while
        // preserving upper-arm direction and the native wrist orientations.
        // This happens after contact fitting so it cannot be bent back by that
        // pass. The deck follows the corrected grabbing wrist by translation.
        if s.christ_extension > 0.0 {
            let before = world.clone();
            for (k, arm) in rig.arms.iter().enumerate() {
                let shoulder = before[arm.upper].w_axis.truncate();
                let elbow = before[arm.fore].w_axis.truncate();
                let wrist = before[arm.hand].w_axis.truncate();
                if let (Some(up), Some(fore)) = ((elbow - shoulder).try_normalize(), (wrist - elbow).try_normalize()) {
                    let bend = up.angle_between(fore);
                    let remaining = bend.min(10.0_f32.to_radians());
                    let straight_fore = Quat::IDENTITY.slerp(Quat::from_rotation_arc(up, fore), remaining / bend.max(1e-6)) * up;
                    let spread = tuned(
                        "CHRIST_ARM_SPREAD", 0.95
                    ).clamp(0.0, 1.0);

                    let elevation = tuned(
                        "CHRIST_ARM_ELEVATION_DEG", 2.0
                    ).clamp(-20.0, 20.0).to_radians();

                    let aimed = rig.arms.iter()
                        .find(|other| other.side != arm.side)
                        .and_then(|other| {
                            let opposite =
                                before[other.upper]
                                    .w_axis.truncate();

                            let middle =
                                (shoulder + opposite) * 0.5;

                            let body_up = rig.spine
                                .map(|i| {
                                    middle -
                                    before[i].w_axis.truncate()
                                })
                                .and_then(|axis| axis.try_normalize())
                                .unwrap_or(Vec3::Z);

                            let across = shoulder - opposite;

                            let lateral = (
                                across -
                                body_up * across.dot(body_up)
                            ).try_normalize()?;

                            let desired = (
                                lateral * elevation.cos() +
                                body_up * elevation.sin()
                            ).normalize_or(lateral);

                            Some(
                                up.lerp(desired, spread)
                                    .normalize_or(up)
                            )
                        })
                        .unwrap_or(up);

                    let swing =
                        Quat::from_rotation_arc(up, aimed);

                    let target =
                        shoulder +
                        aimed * arm.upper_len +
                        (swing * straight_fore) * arm.fore_len;
                    let side =
                        usize::from(arm.side == "RIGHT");

                    let occupied = grip_weights[k]
                        .max(s.grab_hand_weight[side])
                        .clamp(0.0, 1.0);

                    let gesture =
                        s.christ_gesture_fit[side];

                    let extension =
                        s.christ_extension *
                        (1.0 - gesture * (1.0 - occupied));

                    if extension <= 0.0001 {
                        continue;
                    }

                    let target =
                        wrist.lerp(target, extension);
                    let authored = fits[arm.hand].map(|m| quat(&m));
                    solve_arm(arm, target - shoulder, false, authored, &mut fits, &mut debug[k * DEBUG..(k + 1) * DEBUG]);
                    // Re-solving the elbow must not retarget an already fitted
                    // wrist a second time; keep its pre-correction orientation.
                    fits[arm.hand] = authored.map(|q| Mat4::from_quat(q));
                }
            }
            world = place_all(&fits);
            if let Some(board) = s.board.as_ref()
                && let Ok(points) = board_points(board, &s.names, &s.bones, mpu)
            {
                let grip = rig.arms.iter().enumerate().filter_map(|(k, arm)| {
                    let wrist = wrist_of(arm)?;
                    let distance = points.iter().map(|(p, _)| p.distance(wrist)).fold(f32::INFINITY, f32::min);
                    Some((k, fade(distance, GRIP_NEAR, GRIP_FAR)))
                }).max_by(|a, b| a.1.total_cmp(&b.1));
                if let Some((k, _)) = grip.filter(|(_, grip)| *grip > 0.5) {
                    let hand = rig.arms[k].hand;
                    board_shift = Mat4::from_translation(world[hand].w_axis.truncate() - before[hand].w_axis.truncate()) * board_shift;
                }
            }
        }
        // Close the actual palm-to-deck constraints after all pose adjustments.
        // A free deck can follow a retargeted hand; a supported deck stays put.
        // Alternating board translation and arm IK also handles two-hand holds.
        if grabbing && !carrying {
            let strongest = grip_weights.iter().copied().fold(0.0_f32, f32::max);
            for _ in 0..8 {
                let mut residual=Vec3::ZERO; let mut total=0.0;let mut maximum=0.0_f32;
                for (k,arm) in rig.arms.iter().enumerate() {
                    if let Some(contact)=grip_targets[k].filter(|_|grip_weights[k]>0.01) {
                        let palm=world[arm.hand].transform_point3(arm.palm)+body_shift;
                        maximum=maximum.max(palm.distance(board_shift.transform_point3(contact))*grip_weights[k]);
                        residual+=(palm-board_shift.transform_point3(contact))*grip_weights[k];
                        total+=grip_weights[k];
                    }
                }
                if total==0.0 || maximum<0.0001/mpu {break;}
                if free_board > 0.0 {
                    let current = board_shift.w_axis.truncate();
                    let target = (current + residual / total) * strongest;
                    board_shift = Mat4::from_translation(current.lerp(target, free_board));
                }
                if s.christ_extension>0.0 {break;} // retain its authored extension correction
                for (k,arm) in rig.arms.iter().enumerate() {
                    let Some(contact)=grip_targets[k].filter(|_|grip_weights[k]>0.01) else {continue;};
                    let hand_rotation=fits[arm.hand].map(|m|quat(&m));
                    let palm=world[arm.hand].transform_vector3(arm.palm);
                    let target=board_shift.transform_point3(contact)-body_shift-palm;
                    let reached=world[arm.hand].w_axis.truncate();
                    let target=reached.lerp(target,grip_weights[k]);
                    solve_arm(arm,target-world[arm.upper].w_axis.truncate(),false,hand_rotation,&mut fits,&mut debug[k*DEBUG..(k+1)*DEBUG]);
                    fits[arm.hand]=hand_rotation.map(Mat4::from_quat);
                }
                world=place_all(&fits);
            }
        }
        for (k,arm) in rig.arms.iter().enumerate() {
            if let Some(contact)=grip_targets[k].filter(|_|grip_weights[k]>0.01) {
                let palm=world[arm.hand].transform_point3(if carrying { arm.seat } else { arm.palm })+body_shift;
                debug[k*DEBUG+8]=palm.distance(board_shift.transform_point3(contact))*mpu*100.0;
            }
        }
        // Preserve native supported ankle locations when the reaching body
        // shifts. Bend each host leg at its own lengths; retain toe/foot axes.
        if body_shift.length_squared()>1e-12 {
            let ground_up = (s.board_mode == BoardPoseMode::GroundGrab).then(|| {
                s.names.iter().position(|name| name == "SKATEBOARD_ROOT")
                    .and_then(|i| s.bones.get(i))
                    .map(|m| basis().transform_vector3(Mat4::from_cols_array(m).y_axis.truncate()).normalize_or(Vec3::Z))
            }).flatten();
            for (side,weight) in ["LEFT","RIGHT"].into_iter().zip(s.foot_support) {
                if weight<=0.01 {continue;}
                let find=|suffix:&str|rig.bones.iter().rposition(|b|b.skate.as_deref()==Some(format!("{side}{suffix}").as_str()));
                let (Some(hip),Some(knee),Some(ankle),Some(toe))=(find("UPLEG"),find("LEG"),find("FOOT"),find("TOEBASE")) else {continue;};
                let (s0,e0,w0)=(world[hip].w_axis.truncate(),world[knee].w_axis.truncate(),world[ankle].w_axis.truncate());
                let (a,b)=((e0-s0).length(),(w0-e0).length());
                let target=w0-body_shift*weight;
                let delta=target-s0;let Some(toward)=delta.try_normalize() else {continue;};
                let d=delta.length().clamp((a-b).abs()+1e-5,a+b-1e-5);
                let along=(a*a-b*b+d*d)/(2.0*d);let out=(a*a-along*along).max(0.0).sqrt();
                // A planted knee reference and planted ankle must use the
                // same animation space when the reaching body translates.
                let knee_reference=e0-s0-if ground_up.is_some() { body_shift*weight } else { Vec3::ZERO };
                let pole=knee_reference-toward*knee_reference.dot(toward);
                let Some(mut pole)=pole.try_normalize() else {continue;};
                let centre=s0+toward*along;
                if let Some(up)=ground_up {
                    let projected=up-toward*up.dot(toward);
                    let height=projected.length();
                    if height>1e-5 && out>1e-5 {
                        let normal=projected/height;
                        // The feet stay on the deck as the rider translates.
                        // Keep the authored knee's deck-normal clearance too;
                        // otherwise the old pole can choose a below-deck bend.
                        let minimum=(e0-centre-body_shift*weight).dot(up)/(out*height);
                        let minimum=minimum.clamp(-1.0,1.0);
                        let current=pole.dot(normal);
                        if current<minimum {
                            let side=(pole-normal*current).normalize_or(toward.cross(normal));
                            pole=normal*minimum+side*(1.0-minimum*minimum).max(0.0).sqrt();
                        }
                    }
                }
                let e=centre+pole*out;let w=s0+toward*d;
                let old_up=(e0-s0).normalize();let new_up=(e-s0).normalize();
                let old_fore=(w0-e0).normalize();let new_fore=(w-e).normalize();
                let mut up_turn=Quat::from_rotation_arc(old_up,new_up);
                let mut fore_turn=Quat::from_rotation_arc(old_fore,new_fore);
                if ground_up.is_some()
                    && let (Some(old_hinge),Some(new_hinge))=(old_up.cross(old_fore).try_normalize(),new_up.cross(new_fore).try_normalize())
                {
                    // Carry the knee plane with both segments. Independent
                    // shortest arcs can add relative thigh/shin twist, collapsing
                    // the skin even while segment lengths and bend stay valid.
                    let frame=|axis:Vec3,hinge:Vec3|bevy::math::Mat3::from_cols(axis,hinge.cross(axis),hinge);
                    up_turn=Quat::from_mat3(&(frame(new_up,new_hinge)*frame(old_up,old_hinge).transpose())).normalize();
                    fore_turn=Quat::from_mat3(&(frame(new_fore,new_hinge)*frame(old_fore,old_hinge).transpose())).normalize();
                }
                let rotate=|m:Mat4,q:Quat,p:Vec3|{let mut m=Mat4::from_quat(q)*m;m.w_axis=p.extend(1.0);m};
                world[hip]=rotate(world[hip],up_turn,s0);world[knee]=rotate(world[knee],fore_turn,e);
                let shift=w-w0;world[ankle].w_axis=(world[ankle].w_axis.truncate()+shift).extend(1.0);
                world[toe].w_axis=(world[toe].w_axis.truncate()+shift).extend(1.0);
            }
        }
        // Christ Air: extend free legs in the animated body frame.
        // Preserve bone lengths and the complete ankle/toe hierarchy.
        if s.christ_extension > 0.0
            && s.board_mode == BoardPoseMode::AirGrab
        {
            let extension = tuned(
                "CHRIST_LEG_EXTENSION", 0.90
            ).clamp(0.0, 1.0);

            let knee_bend = tuned(
                "CHRIST_KNEE_DEG", 30.0
            ).clamp(0.0, 35.0).to_radians();

            let spread = tuned(
                "CHRIST_LEG_SPREAD_DEG", 4.0
            ).clamp(0.0, 20.0).to_radians();

            let find_leg = |side: &str, part: &str| {
                let name = format!("{side}{part}");

                rig.bones.iter().rposition(
                    |bone| bone.skate.as_deref()
                        == Some(name.as_str())
                )
            };

            let rotate_chain = |
                matrices: &mut [Mat4],
                root: usize,
                pivot: Vec3,
                rotation: Quat
            | {
                let transform =
                    Mat4::from_translation(pivot) *
                    Mat4::from_quat(rotation) *
                    Mat4::from_translation(-pivot);

                for (i, matrix) in matrices
                    .iter_mut().enumerate()
                {
                    if rig.below(i, root) {
                        *matrix = transform * *matrix;
                    }
                }
            };

            if let (Some(left), Some(right)) = (
                find_leg("LEFT", "UPLEG"),
                find_leg("RIGHT", "UPLEG")
            ) {
                let left_pos =
                    world[left].w_axis.truncate();

                let right_pos =
                    world[right].w_axis.truncate();

                let hips =
                    (left_pos + right_pos) * 0.5;

                let body_up = if rig.arms.len() >= 2 {
                    let shoulders = (
                        world[rig.arms[0].upper]
                            .w_axis.truncate() +
                        world[rig.arms[1].upper]
                            .w_axis.truncate()
                    ) * 0.5;

                    (shoulders - hips)
                        .normalize_or(Vec3::Z)
                } else {
                    Vec3::Z
                };

                for (side, support) in
                    ["LEFT", "RIGHT"].into_iter()
                        .zip(s.foot_support)
                {
                    let weight =
                        s.christ_extension *
                        extension *
                        (1.0 - support.clamp(0.0, 1.0));

                    if weight <= 0.001 {
                        continue;
                    }

                    let (
                        Some(hip),
                        Some(knee),
                        Some(ankle)
                    ) = (
                        find_leg(side, "UPLEG"),
                        find_leg(side, "LEG"),
                        find_leg(side, "FOOT")
                    ) else {
                        continue;
                    };

                    let hip_pos =
                        world[hip].w_axis.truncate();

                    let knee_pos =
                        world[knee].w_axis.truncate();

                    let Some(upper) =
                        (knee_pos - hip_pos)
                            .try_normalize()
                    else {
                        continue;
                    };

                    let across = hip_pos - hips;

                    let outward = (
                        across -
                        body_up * across.dot(body_up)
                    ).normalize_or(Vec3::ZERO);

                    let desired = (
                        -body_up * spread.cos() +
                        outward * spread.sin()
                    ).normalize_or(-body_up);

                    let target_upper =
                        upper.lerp(desired, weight)
                            .normalize_or(upper);

                    rotate_chain(
                        &mut world,
                        hip,
                        hip_pos,
                        Quat::from_rotation_arc(
                            upper, target_upper
                        )
                    );

                    let knee_pos =
                        world[knee].w_axis.truncate();

                    let ankle_pos =
                        world[ankle].w_axis.truncate();

                    let Some(shin) =
                        (ankle_pos - knee_pos)
                            .try_normalize()
                    else {
                        continue;
                    };

                    let thigh =
                        (knee_pos - hip_pos)
                            .normalize_or(target_upper);

                    let bend =
                        thigh.angle_between(shin);

                    if bend > 0.00001 {
                        let wanted =
                            bend + (
                                bend.min(knee_bend) - bend
                            ) * weight;

                        let target_shin =
                            Quat::IDENTITY.slerp(
                                Quat::from_rotation_arc(
                                    thigh, shin
                                ),
                                wanted / bend
                            ) * thigh;

                        rotate_chain(
                            &mut world,
                            knee,
                            knee_pos,
                            Quat::from_rotation_arc(
                                shin,
                                target_shin
                                    .normalize_or(shin)
                            )
                        );
                    }
                }
            }
        }

        // Skate's bones are relative to the skater (animation space); the root
        // places them in the world.
        if tuned("GROUND_AIR_DOUBLE_POSE", 1.0) > 0.5 {
            let board_frame = (|| -> Option<Mat4> {
                let board = s.board.as_ref()?;
                let i = s.names.iter()
                    .position(|n| n == "SKATEBOARD_ROOT")?;
                let raw = Mat4::from_cols_array(s.bones.get(i)?);
                let converted = basis() * raw * basis().inverse();
                let visual = board_visual_transform(
                    board, &s.names, &s.bones, mpu
                ).ok()?;

                let origin = visual.transform_point3(
                    from_skate(raw.w_axis.truncate(), mpu)
                );

                Some(board_shift * Mat4::from_rotation_translation(
                    Quat::from_mat4(&converted).normalize(),
                    origin
                ))
            })();

            let left = rig.bones.iter()
                .rposition(|b| b.skate.as_deref() == Some("LEFTFOOT"));
            let right = rig.bones.iter()
                .rposition(|b| b.skate.as_deref() == Some("RIGHTFOOT"));

            if let (Some(frame), Some(l), Some(r)) =
                (board_frame, left, right) {

                let foot_axis =
                    posed_of("LEFTFOOT")
                        .zip(posed_of("RIGHTFOOT"))
                        .map(|(left, right)| {
                            left.w_axis.truncate()
                                - right.w_axis.truncate()
                        })
                        .unwrap_or_else(|| {
                            world[l].w_axis.truncate()
                                - world[r].w_axis.truncate()
                        });

                let frame =
                    if frame.y_axis.truncate()
                        .dot(foot_axis) < 0.0
                    {
                        frame * Mat4::from_quat(
                            Quat::from_axis_angle(
                                Vec3::Z,
                                std::f32::consts::PI
                            )
                        )
                    } else {
                        frame
                    };

                let inv = frame.inverse();

                let slot =
                    s.ground_air_stance_key.min(1) as usize;

                if s.ground_air_last_slot != Some(slot)
                    || !s.ground_air_stance_stable
                {
                    s.ground_air_blend = 0.0;
                }

                s.ground_air_last_slot = Some(slot);

                if !s.ground_air_cache_checked[slot] {
                    s.ground_air_cache_checked[slot] = true;

                    if let Some(path) =
                        ground_double_cache_path(s, rig, slot)
                    {
                        if let Ok(data) = std::fs::read(&path) {
                            if let Ok(saved) =
                                serde_json::from_slice::<Vec<[f32; 16]>>(&data)
                            {
                                let matrices: Vec<Mat4> = saved.iter()
                                    .map(Mat4::from_cols_array)
                                    .collect();

                                if matrices.len() == world.len()
                                    && matrices.iter().all(|m| {
                                        m.is_finite()
                                        && m.determinant().abs() > 1e-6
                                    })
                                {
                                    s.ground_air_pose[slot] =
                                        Some(matrices);
                                }
                            }
                        }
                    }
                }

                let capture =
                    s.board_mode == BoardPoseMode::AirGrab
                    && s.animation.as_deref() == Some("BLEND_DBL_TWEAK")
                    && s.animation_phase >= 0.15
                    && s.foot_support.iter().all(|&v| v > 0.95)
                    && grip_weights.len() == 2
                    && grip_weights.iter().all(|&v| v > 0.95)
                    && debug.get(8).is_some_and(
                        |&v| v.is_finite() && v < 1.0
                    )
                    && debug.get(17).is_some_and(
                        |&v| v.is_finite() && v < 1.0
                    );

                let capture =
                    capture && s.ground_air_stance_stable;

                let new_capture =
                    capture && s.ground_air_pose[slot].is_none();

                if new_capture {
                    s.ground_air_pose[slot] = Some(
                        world.iter().map(|m| {
                            inv * Mat4::from_translation(body_shift) * *m
                        }).collect()
                    );
                }

                if new_capture {
                    if let Some(saved) = &s.ground_air_pose[slot] {
                        if let Some(path) =
                            ground_double_cache_path(s, rig, slot)
                        {
                            let data: Vec<[f32; 16]> = saved.iter()
                                .map(Mat4::to_cols_array)
                                .collect();

                            if let Ok(bytes) =
                                serde_json::to_vec(&data)
                            {
                                if let Some(parent) = path.parent() {
                                    if std::fs::create_dir_all(parent).is_ok() {
                                        let _ = std::fs::write(&path, bytes);
                                    }
                                }
                            }
                        }
                    }
                }

                let grounded = matches!(
                    s.board_mode,
                    BoardPoseMode::GroundGrab | BoardPoseMode::Riding
                );

                let want_pose =
                    s.board_mode == BoardPoseMode::GroundGrab
                    && matches!(
                        s.animation.as_deref(),
                        Some("BLEND_DBLGRAB") |
                        Some("BLEND_DBLGRAB_INTO")
                    )
                    && s.ground_air_pose[slot].is_some();

                if grounded
                    && s.ground_air_stance_stable
                    && s.ground_air_pose[slot].is_some()
                {
                    let target: f32 = if want_pose { 1.0 } else { 0.0 };
                    let step = (elapsed / 8.0).clamp(0.0, 1.0);

                    s.ground_air_blend +=
                        (target - s.ground_air_blend)
                            .clamp(-step, step);
                } else {
                    s.ground_air_blend = 0.0;
                }

                if s.ground_air_blend > 0.0
                    && let Some(reference) = &s.ground_air_pose[slot]
                    && reference.len() == world.len()
                {
                    let offset = Mat4::from_translation(-body_shift);

                    for (m, saved) in world.iter_mut().zip(reference) {
                        let target = offset * frame * *saved;
                        *m = render_transform(
                            *m, target, s.ground_air_blend
                        );
                    }

                    replay_grips = [0.0; 14];
                    replay_deck_joint = None;
                }
            } else {
                s.ground_air_blend = 0.0;
            }
        } else {
            s.ground_air_blend = 0.0;
        }

        // Correct clothing vertices weighted to the unmapped
        // skin root. Apply only after the final pose and
        // contact corrections, without moving its children.

        let pelvis_root_follow =
            tuned("PELVIS_ROOT_FOLLOW", 1.0)
                .clamp(0.0, 1.0);

        if pelvis_root_follow > 0.0 {
            if let Some(pelvis) = rig.bones.iter()
                .position(|bone| {
                    bone.skate.as_deref() == Some("HIPS")
                })
            {
                if let Some(skin_root) =
                    rig.bones[pelvis].parent
                {
                    if rig.bones[skin_root].parent.is_none()
                        && rig.bones[skin_root].skate.is_none()
                    {
                        let target =
                            world[pelvis] *
                            rig.bones[pelvis].bind.inverse() *
                            rig.bones[skin_root].bind;

                        if target.is_finite() {
                            world[skin_root] = render_transform(
                                world[skin_root],
                                target,
                                pelvis_root_follow
                            );
                        }
                    }
                }
            }
        }

        let root = Mat4::from_cols_array(&s.pose.as_ref().map(|p| p.root).unwrap_or_default()) * Mat4::from_translation(body_shift);
        let out = unsafe { std::slice::from_raw_parts_mut(out, n * 16) };
        for (dst, w) in out.chunks_exact_mut(16).zip(&world) {
            let placed = root * *w;
            if !placed.is_finite() {
                return Err("the fitted pose is not finite".into());
            }
            dst.copy_from_slice(&placed.to_cols_array());
        }
        if let Some(path) = trace_path {
            use std::io::Write;
            let matrices = |v: &[Mat4]| v.iter().map(Mat4::to_cols_array).collect::<Vec<_>>();
            let source: Vec<_> = ["HIPS", "SPINE2", "LEFTARM", "LEFTFOREARM", "LEFTHAND", "RIGHTARM", "RIGHTFOREARM", "RIGHTHAND",
                "LEFTUPLEG", "LEFTLEG", "LEFTFOOT", "LEFTTOEBASE", "RIGHTUPLEG", "RIGHTLEG", "RIGHTFOOT", "RIGHTTOEBASE", "SKATEBOARD_ROOT"]
                .iter().filter_map(|name| posed_of(name).map(|m| (*name, m.to_cols_array()))).collect();
            let entry = serde_json::json!({"tick": s.pose.as_ref().map(|p| p.tick),
"ground_air_stance_key": s.ground_air_stance_key,
"ground_air_stance_stable": s.ground_air_stance_stable,
"ground_air_slot": s.ground_air_last_slot,
"travel_root": s.pose.as_ref().map(|p| p.root),
"travel_velocity": s.pose.as_ref().map(|p| p.velocity), "render_time":s.render_time, "gesture": gesturing,
                "stage": diagnostic_stage, "animation_phase":s.animation_phase, "christ_extension": s.christ_extension, "push_arm_fit": s.push_arm_fit * compact,
                "handcuffs_fit": s.handcuffs_fit * compact, "animation":s.animation,"board_mode":match s.board_mode {BoardPoseMode::Riding=>"riding",BoardPoseMode::GroundGrab=>"ground-grab",BoardPoseMode::AirGrab=>"air-grab",BoardPoseMode::Carrying=>"carrying",BoardPoseMode::Free=>"free"},
                "grip_targets":grip_targets.iter().map(|c|c.map(|c|board_shift.transform_point3(c).to_array())).collect::<Vec<_>>(),
                "grip_weights":grip_weights,"grab_hands":s.grab_hands,"foot_support":s.foot_support,"body_shift":body_shift.to_array(),"board_shift":board_shift.to_cols_array(),
                "helper_swing": tuned("HELPER_SWING", 1.0), "source": source,
                "bind": rig.bones.iter().map(|b| (b.skate.as_deref(), b.parent, b.bind.to_cols_array())).collect::<Vec<_>>(),
                "fitted": matrices(&place_all(fitted_trace.as_ref().unwrap())),
                "initial": matrices(initial_trace.as_ref().unwrap()), "final": matrices(&world), "debug": debug});
            if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(path) {
                let _ = writeln!(f, "{entry}");
            }
        }
        s.rig_debug = debug;
        s.replay_grips = replay_grips;
        s.replay_deck_joint = replay_deck_joint;
        s.board_shift = board_shift;
        s.contact_time = s.render_time;
        s.contact_body_shift=body_shift;
        Ok(n as c_int)
    })();
    report(done, -1)
}

/// Weight, deck-bind-space contact and hand-local palm offset for each arm.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_replay_grips(session: *mut SkSession, out: *mut f32) -> c_int {
    report((|| {
        let s = unsafe { handle(session) }?;
        if out.is_null() { return Err("out is null".into()); }
        unsafe { std::slice::from_raw_parts_mut(out, 14) }.copy_from_slice(&s.replay_grips);
        Ok(s.replay_deck_joint.map_or(-1, |joint| joint as c_int))
    })(), -1)
}

/// Native push-contact counters accumulated on the worker, including ticks
/// between host frames. Left/right are anatomical, independent of stance.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct SkPushState {
    active: u32,
    contact_foot: i32,
    contacts: [u32; 2],
    speed: f32,
}
impl Default for SkPushState {
    fn default() -> Self { Self { active: 0, contact_foot: -1, contacts: [0; 2], speed: 0.0 } }
}
const _: () = assert!(size_of::<SkPushState>() == 20);
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_preparing_pop(session: *mut SkSession) -> c_int {
    report((|| { let s = unsafe { handle(session) }?; Ok(c_int::from(s.snapshot.preparing)) })(), -1)
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_push_state(session: *mut SkSession, out: *mut SkPushState) -> c_int {
    report((|| {
        let s = unsafe { handle(session) }?;
        let out = unsafe { out.as_mut() }.ok_or("out is null")?;
        *out = s.snapshot.push;
        Ok(0)
    })(), -1)
}

/// Left/right push contact weight and sample time relative to SkPose.tick.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_pose_contacts(session: *mut SkSession, out: *mut f32) -> c_int {
    report((|| {
        let s = unsafe { handle(session) }?;
        let pose = s.pose.as_ref().ok_or("no pose yet")?;
        if out.is_null() { return Err("out is null".into()); }
        let values = [s.push_contact[0], s.push_contact[1], (s.render_time - pose.tick as f64) as f32];
        unsafe { std::slice::from_raw_parts_mut(out, 3) }.copy_from_slice(&values);
        Ok(0)
    })(), -1)
}

/// Published trick-plant weights and the native surface point and normal.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_ground_plant(session: *mut SkSession, out: *mut f32) -> c_int {
    report((|| {
        let s = unsafe { handle(session) }?;
        if out.is_null() { return Err("out is null".into()); }
        unsafe { std::slice::from_raw_parts_mut(out, 8) }.copy_from_slice(&s.ground_plant);
        Ok(0)
    })(), -1)
}

/// Render-only support from the SAME published pose used by the rig and board.
/// Does not change native input, animation, collision or physics.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_foot_support(session: *mut SkSession, out: *mut f32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        if out.is_null() { return Err("out is null".into()); }
        let root = Mat4::from_cols_array(&s.pose.as_ref().ok_or("no pose yet")?.root);
        let up = s.names.iter().position(|n| n == "SKATEBOARD_ROOT")
            .and_then(|i| s.bones.get(i))
            .map(|b| root.transform_vector3(basis().transform_vector3(Mat4::from_cols_array(b).y_axis.truncate())).normalize_or_zero())
            .ok_or("no skateboard root")?;
        let values = [s.foot_support[0], s.foot_support[1], up.x, up.y, up.z];
        unsafe { std::slice::from_raw_parts_mut(out, 5) }.copy_from_slice(&values);
        Ok(0)
    })();
    report(done, -1)
}

// ----------------------------------------------------------------- board

/// One surface of the skateboard (deck, trucks, wheels), for the host to draw.
#[repr(C)]
pub struct SkBoardSurface {
    pub first_vertex: u32, // its vertices in sk_board_pose's output
    pub vertex_count: u32,
    pub indices: *const u16, // triangle list, relative to first_vertex
    pub index_count: u32,
    pub uvs: *const f32, // u, v per vertex of this surface
    pub rgba: *const u8, // its texture, width * height * 4 bytes, top row first
    pub width: u32,
    pub height: u32,
}
#[cfg(target_pointer_width = "32")]
const _: () = assert!(size_of::<SkBoardSurface>() == 32);

#[derive(serde::Deserialize)]
struct BoardFile {
    joints: Vec<BoardJointFile>,
    surfaces: Vec<BoardSurfaceFile>,
    textures: Vec<BoardTexture>,
}
#[derive(serde::Deserialize)]
struct BoardJointFile {
    target: String,
}
#[derive(serde::Deserialize)]
struct BoardSurfaceFile {
    texture: usize,
    vertices: Vec<BoardVertex>,
    indices: Vec<u32>,
}
#[derive(serde::Deserialize)]
struct BoardVertex {
    position: [f32; 3],
    normal: [f32; 3],
    uv: u32, // two IW4 halves: u high, v low
    joints: [usize; 4],
    weights: [f32; 4],
}
#[derive(serde::Deserialize)]
struct BoardTexture {
    width: u32,
    height: u32,
    rgba: Vec<u8>,
}
#[derive(serde::Deserialize)]
struct InverseBind {
    name: String,
    inverse_bind: [f32; 16],
}

/// The skateboard from the converted data, skinned to the skater's board
/// bones as the mashup does it (render_anim/src/skate/rig.rs::board).
struct Board {
    joints: Vec<(String, Mat4)>, // the Skate bone, and what takes a vertex into its space
    vertices: Vec<BoardVertex>,
    uvs: Vec<[f32; 2]>,
    surfaces: Vec<(u32, u32, usize)>, // first vertex, vertex count, texture
    indices: Vec<Vec<u16>>,
    textures: Vec<BoardTexture>,
    deck_rim: Vec<[u16; 2]>,
    scale_pivot: Vec3, // board-root local, at the level of the bind-pose tires
}

/// One half of IW4's packed texture coordinates (Vec2UnpackTexCoords).
fn unpack_half(h: u32) -> f32 {
    let h = h & 0xffff;
    if h == 0 {
        return 0.0;
    }
    let magnitude = (((h & 0x3fff) << 14).wrapping_sub(!(h << 14) & 0x1000_0000) ^ 0x8000_0001) >> 1;
    f32::from_bits(((h & 0x8000) << 16) | magnitude)
}

fn load_board(root: &std::path::Path) -> Result<Board, String> {
    board_export::ensure(root)?;
    let read = |name: &str| std::fs::read(root.join(name)).map_err(|e| format!("cannot read {name}: {e}"));
    let file: BoardFile = serde_json::from_slice(&read("board.json")?).map_err(|e| format!("board.json: {e}"))?;
    let binds: Vec<InverseBind> = serde_json::from_slice(&read("rig.json")?).map_err(|e| format!("rig.json: {e}"))?;
    // The inverse binds are Z up; the skater's bones are Skate's Y up.
    let rb = Mat4::from_cols(Vec4::X, -Vec4::Z, Vec4::Y, Vec4::W);
    let joints = file
        .joints
        .iter()
        .map(|j| {
            let bind = binds.iter().find(|b| b.name == j.target).ok_or_else(|| format!("rig.json has no bone {}", j.target))?;
            Ok((j.target.clone(), rb * Mat4::from_cols_array(&bind.inverse_bind)))
        })
        .collect::<Result<Vec<_>, String>>()?;
    for (i, t) in file.textures.iter().enumerate() {
        if t.rgba.len() != (t.width * t.height * 4) as usize {
            return Err(format!("board texture {i} is not {}x{} RGBA", t.width, t.height));
        }
    }
    let mut board = Board { joints, vertices: Vec::new(), uvs: Vec::new(), surfaces: Vec::new(), indices: Vec::new(), textures: file.textures,
        deck_rim: Vec::new(), scale_pivot: Vec3::ZERO };
    for (i, s) in file.surfaces.into_iter().enumerate() {
        let bad = s.texture >= board.textures.len()
            || s.vertices.len() > usize::from(u16::MAX)
            || s.indices.iter().any(|&k| k as usize >= s.vertices.len())
            || s.vertices.iter().any(|v| v.joints.iter().any(|&j| j >= board.joints.len()));
        if bad {
            return Err(format!("board surface {i} is malformed"));
        }
        board.surfaces.push((board.vertices.len() as u32, s.vertices.len() as u32, s.texture));
        board.indices.push(s.indices.iter().map(|&k| k as u16).collect());
        board.uvs.extend(s.vertices.iter().map(|v| [unpack_half(v.uv >> 16), unpack_half(v.uv)]));
        board.vertices.extend(s.vertices);
    }
    if let Some((first, count, _)) = board.surfaces.first() {
        board.deck_rim = deck_rim(&board.vertices[*first as usize..(*first + *count) as usize], &board.indices[0]);
    }
    if let Some((_, to_root)) = board.joints.iter().find(|(name, _)| name == "SKATEBOARD_ROOT") {
        let tire_height = board.vertices.iter().filter(|v| v.joints.iter().zip(v.weights).any(|(&joint, weight)| {
            weight > 0.5 && board.joints[joint].0.contains("_WHEEL")
        })).map(|v| to_root.transform_point3(Vec3::from_array(v.position)).y)
            .filter(|height| height.is_finite()).min_by(f32::total_cmp);
        if let Some(height) = tire_height { board.scale_pivot.y = height; }
    }
    Ok(board)
}

/// The lip where the grip-tape surface meets the deck's sidewall. Weld by
/// position because the two surfaces can duplicate vertices at a UV seam.
fn deck_rim(vertices: &[BoardVertex], indices: &[u16]) -> Vec<[u16; 2]> {
    let mut edges = std::collections::BTreeMap::new();
    for t in indices.chunks_exact(3) {
        let position = |i: u16| Vec3::from_array(vertices[i as usize].position);
        let (a, b, c) = (position(t[0]), position(t[1]), position(t[2]));
        let Some(normal) = (b - a).cross(c - a).try_normalize() else { continue; };
        let face = if normal.y > 0.65 { 1 } else if normal.y > -0.65 { 2 } else { 4 };
        for pair in [[t[0], t[1]], [t[1], t[2]], [t[2], t[0]]] {
            let mut key = pair.map(|i| vertices[i as usize].position.map(|x| if x == 0.0 { 0 } else { x.to_bits() }));
            key.sort_unstable();
            let (faces, _) = edges.entry(key).or_insert((0, pair));
            *faces |= face;
        }
    }
    edges.into_values().filter_map(|(faces, pair)| (faces == 3).then_some(pair)).collect()
}

fn closest_deck_rim(board: &Board, points: &[(Vec3, Vec3)], p: Vec3, rail: Option<(Vec3, Vec3, f32)>) -> Option<Vec3> {
    let offset = board.surfaces.first()?.0 as usize;
    board.deck_rim.iter().filter_map(|[a, b]| {
        let (a, b) = (points[offset + *a as usize].0, points[offset + *b as usize].0);
        let edge = b - a;
        let len = edge.length_squared();
        if let Some((origin, side, width)) = rail && ((a + b) * 0.5 - origin).dot(side) < width { return None; }
        (len > 1e-12).then(|| a + edge * ((p - a).dot(edge) / len).clamp(0.0, 1.0))
    }).min_by(|a, b| a.distance_squared(p).total_cmp(&b.distance_squared(p)))
}

/// The board's vertices (position, normal) where the skater holds it, in
/// root-relative host space.
fn board_points_unscaled(board: &Board, names: &[String], bones: &[[f32; 16]], mpu: f32) -> Result<Vec<(Vec3, Vec3)>, String> {
    // Only the bones the vertices use need to exist in the skater.
    let mut used = vec![false; board.joints.len()];
    for v in &board.vertices {
        for (j, w) in v.joints.iter().zip(v.weights) {
            used[*j] |= w != 0.0;
        }
    }
    let matrices = board
        .joints
        .iter()
        .zip(&used)
        .map(|((name, to_joint), &used)| {
            if !used {
                return Ok(Mat4::IDENTITY);
            }
            let k = names.iter().position(|n| n == name).ok_or_else(|| format!("the skater has no bone {name}"))?;
            Ok(Mat4::from_cols_array(bones.get(k).ok_or("the pose has fewer bones than names")?) * *to_joint)
        })
        .collect::<Result<Vec<Mat4>, String>>()?;
    let b = basis();
    Ok(board
        .vertices
        .iter()
        .map(|v| {
            let (mut p, mut normal) = (Vec3::ZERO, Vec3::ZERO);
            for (&j, &w) in v.joints.iter().zip(&v.weights) {
                if w != 0.0 {
                    p += matrices[j].transform_point3(Vec3::from_array(v.position)) * w;
                    normal += matrices[j].transform_vector3(Vec3::from_array(v.normal)) * w;
                }
            }
            (from_skate(p, mpu), b.transform_vector3(normal))
        })
        .collect())
}

fn closest_triangle_point(p:Vec3,a:Vec3,b:Vec3,c:Vec3)->Vec3 {
    let (ab,ac,ap)=(b-a,c-a,p-a);let (d1,d2)=(ab.dot(ap),ac.dot(ap));
    if d1<=0.0&&d2<=0.0{return a;}
    let bp=p-b;let (d3,d4)=(ab.dot(bp),ac.dot(bp));if d3>=0.0&&d4<=d3{return b;}
    let vc=d1*d4-d3*d2;if vc<=0.0&&d1>=0.0&&d3<=0.0{return a+ab*(d1/(d1-d3));}
    let cp=p-c;let (d5,d6)=(ab.dot(cp),ac.dot(cp));if d6>=0.0&&d5<=d6{return c;}
    let vb=d5*d2-d1*d6;if vb<=0.0&&d2>=0.0&&d6<=0.0{return a+ac*(d2/(d2-d6));}
    let va=d3*d6-d5*d4;if va<=0.0&&d4-d3>=0.0&&d5-d6>=0.0{return b+(c-b)*((d4-d3)/((d4-d3)+(d5-d6)));}
    let sum=va+vb+vc;if sum.abs()<1e-12{return a;}
    a+ab*(vb/sum)+ac*(vc/sum)
}
fn closest_deck_point(board:&Board,points:&[(Vec3,Vec3)],p:Vec3)->Option<Vec3>{
    let offset=board.surfaces.first()?.0 as usize;
    board.indices.first()?.chunks_exact(3).filter_map(|t|{
        let (a,b,c)=(points.get(offset+t[0] as usize)?.0,points.get(offset+t[1] as usize)?.0,points.get(offset+t[2] as usize)?.0);
        let q=closest_triangle_point(p,a,b,c);q.is_finite().then_some(q)
    }).min_by(|a,b|a.distance_squared(p).total_cmp(&b.distance_squared(p)))
}
// Keep the tread plane at its native level when scaling the board. The same
// anchor serves the visual deck, grip targets and recorded replay joints.
fn board_visual_transform(board: &Board, names: &[String], bones: &[[f32;16]], mpu: f32) -> Result<Mat4,String> {
    let root = names.iter().position(|n| n == "SKATEBOARD_ROOT").and_then(|i| bones.get(i))
        .ok_or("No skateboard root for visual sizing")?;
    let pivot = from_skate(Mat4::from_cols_array(root).transform_point3(board.scale_pivot), mpu);
    let scale = tuned("BOARD_VISUAL_SCALE",1.20).clamp(1.0,1.5);
    Ok(Mat4::from_translation(pivot)*Mat4::from_scale(Vec3::splat(scale))*Mat4::from_translation(-pivot))
}
fn board_points(board: &Board, names: &[String], bones: &[[f32;16]], mpu: f32) -> Result<Vec<(Vec3,Vec3)>,String> {
    let transform = board_visual_transform(board,names,bones,mpu)?;
    Ok(board_points_unscaled(board,names,bones,mpu)?.into_iter().map(|(p,n)| (transform.transform_point3(p),n)).collect())
}

/// The skateboard's surfaces (loaded from board.json on the first call):
/// writes up to `max` into `out` and returns how many there are. The
/// pointers stay valid until the session is freed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_board_mesh(session: *mut SkSession, out: *mut SkBoardSurface, max: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        if s.board.is_none() {
            s.board = Some(load_board(&s.root)?);
        }
        let board = s.board.as_ref().expect("just loaded");
        for (i, &(first, count, texture)) in board.surfaces.iter().enumerate().take(max as usize) {
            if out.is_null() {
                break;
            }
            let t = &board.textures[texture];
            let uvs = &board.uvs[first as usize..(first + count) as usize];
            unsafe {
                *out.add(i) = SkBoardSurface {
                    first_vertex: first,
                    vertex_count: count,
                    indices: board.indices[i].as_ptr(),
                    index_count: board.indices[i].len() as u32,
                    uvs: uvs.as_ptr().cast(),
                    rgba: t.rgba.as_ptr(),
                    width: t.width,
                    height: t.height,
                };
            }
        }
        Ok(board.surfaces.len() as c_int)
    })();
    report(done, -1)
}

/// The board as the skater holds it now: 6 floats per vertex (position,
/// normal) in host world space, written to `out`. Returns the vertex count.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_board_pose(session: *mut SkSession, out: *mut f32, max_vertices: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let board = s.board.as_ref().ok_or("call sk_board_mesh first")?;
        let pose = s.pose.as_ref().ok_or("no pose yet: call sk_activate first")?;
        let n = board.vertices.len();
        if (max_vertices as usize) < n || out.is_null() {
            return Err(format!("out holds {max_vertices} vertices; the board has {n}"));
        }
        let placed = board_points(board, &s.names, &s.bones, s.meters_per_unit)?;
        // In a hand, sk_rig_pose moved it to the host's (board_shift).
        let world = Mat4::from_cols_array(&pose.root) * s.board_shift;
        let out = unsafe { std::slice::from_raw_parts_mut(out, n * 6) };
        for ((p, normal), dst) in placed.iter().zip(out.chunks_exact_mut(6)) {
            let p = world.transform_point3(*p);
            let normal = world.transform_vector3(*normal).normalize_or_zero();
            dst.copy_from_slice(&[p.x, p.y, p.z, normal.x, normal.y, normal.z]);
        }
        Ok(n as c_int)
    })();
    report(done, -1)
}

/// Replays (SanAnskateas): the board's joints where the skater holds it now,
/// 16 floats each (column-major, host world space: a joint's matrix takes the
/// board's bind-pose vertices straight to where `sk_board_pose` puts them).
/// Writes up to `max` joints; returns how many there are (a few).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_board_joints(session: *mut SkSession, out: *mut f32, max: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let board = s.board.as_ref().ok_or("call sk_board_mesh first")?;
        let pose = s.pose.as_ref().ok_or("no pose yet: call sk_activate first")?;
        let visual = board_visual_transform(board,&s.names,&s.bones,s.meters_per_unit)?;
        let world = Mat4::from_cols_array(&pose.root) * s.board_shift * visual * Mat4::from_scale(Vec3::splat(1.0 / s.meters_per_unit)) * basis();
        let n = board.joints.len().min(max as usize);
        if n > 0 && out.is_null() {
            return Err("out is null".into());
        }
        let out = unsafe { std::slice::from_raw_parts_mut(out, n * 16) };
        for ((name, to_joint), dst) in board.joints.iter().zip(out.chunks_exact_mut(16)) {
            let m = match s.names.iter().position(|b| b == name).and_then(|k| s.bones.get(k)) {
                Some(bone) => world * Mat4::from_cols_array(bone) * *to_joint,
                None => Mat4::IDENTITY, // a joint no vertex uses (see board_points)
            };
            dst.copy_from_slice(&m.to_cols_array());
        }
        Ok(board.joints.len() as c_int)
    })();
    report(done, -1)
}

/// Bind-mesh pivots for skin-matrix replay interpolation. A skin matrix's
/// translation is NOT its joint centre: it contains the rotating inverse bind.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_board_pivots(session: *mut SkSession, out: *mut f32, max: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let board = s.board.as_ref().ok_or("call sk_board_mesh first")?;
        let n = board.joints.len().min(max as usize);
        if n > 0 && out.is_null() { return Err("out is null".into()); }
        if n > 0 {
            let dst = unsafe { std::slice::from_raw_parts_mut(out, n * 3) };
            for ((_, bind), p) in board.joints.iter().zip(dst.chunks_exact_mut(3)) {
                p.copy_from_slice(&bind.inverse().transform_point3(Vec3::ZERO).to_array());
            }
        }
        Ok(board.joints.len() as c_int)
    })();
    report(done, -1)
}

/// Replays: the board posed by joints as `sk_board_joints` wrote them
/// (`count` of them), into `out` as `sk_board_pose` does. Returns the vertex count.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_board_pose_joints(session: *mut SkSession, joints: *const f32, count: u32, out: *mut f32, max_vertices: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let board = s.board.as_ref().ok_or("call sk_board_mesh first")?;
        if count as usize != board.joints.len() {
            return Err(format!("{count} joints given; the board has {}", board.joints.len()));
        }
        let joints: Vec<Mat4> = unsafe { slice(joints, count as usize * 16) }?.chunks_exact(16).map(Mat4::from_cols_slice).collect();
        let n = board.vertices.len();
        if (max_vertices as usize) < n || out.is_null() {
            return Err(format!("out holds {max_vertices} vertices; the board has {n}"));
        }
        let out = unsafe { std::slice::from_raw_parts_mut(out, n * 6) };
        for (v, dst) in board.vertices.iter().zip(out.chunks_exact_mut(6)) {
            let (mut p, mut normal) = (Vec3::ZERO, Vec3::ZERO);
            for (&j, &w) in v.joints.iter().zip(&v.weights) {
                if w != 0.0 {
                    p += joints[j].transform_point3(Vec3::from_array(v.position)) * w;
                    normal += joints[j].transform_vector3(Vec3::from_array(v.normal)) * w;
                }
            }
            let normal = normal.normalize_or_zero();
            dst.copy_from_slice(&[p.x, p.y, p.z, normal.x, normal.y, normal.z]);
        }
        Ok(n as c_int)
    })();
    report(done, -1)
}

/// What the last `sk_rig_pose` did with each arm, 6 floats per arm (see
/// the arm solver): copies up to `count` floats and returns how many there are.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_rig_debug(session: *mut SkSession, out: *mut f32, count: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let n = s.rig_debug.len().min(count as usize);
        if n > 0 && !out.is_null() {
            unsafe { std::slice::from_raw_parts_mut(out, n) }.copy_from_slice(&s.rig_debug[..n]);
        }
        Ok(s.rig_debug.len() as c_int)
    })();
    report(done, -1)
}

/// Puts the skater on the board at `position` (host space), facing `yaw`:
/// radians counter-clockwise from the host's +X axis around +Z.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_activate(session: *mut SkSession, position: *const f32, yaw: f32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let at = Vec3::from_slice(unsafe { slice(position, 3) }?);
        let spawn = to_skate(at, s.meters_per_unit).to_array();
        let heading = yaw + std::f32::consts::FRAC_PI_2;
        let pose = s.call(move |w| {
            w.accumulated = 0.;
            let pose = w.session.activate(spawn, heading)?;
            w.track.reset_state(&w.session);
            Ok(pose)
        })?;
        s.previous = None;
        s.fraction = None;
        s.unpublished = false;
        s.pending_dt = 0.;
        s.contact_time = pose.tick as f64;
        s.contact_body_shift=Vec3::ZERO;
        s.christ_extension = 0.0;
        s.christ_gesture_fit = [0.0; 2];
        s.render_time = pose.tick as f64;
        s.push_arm_fit = 0.0;
        s.handcuffs_fit = 0.0;
        s.store(&pose, None, 1.0)?;
        s.latest = Some(pose);
        Ok(0)
    })();
    report(done, -1)
}

/// Gives the board and skater a velocity (host units per second, host space),
/// e.g. to carry the host character's momentum onto the board. Call right
/// after `sk_activate`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_set_velocity(session: *mut SkSession, velocity: *const f32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let v = Vec3::from_slice(unsafe { slice(velocity, 3) }?);
        if !v.is_finite() {
            return Err("velocity is not finite".into());
        }
        let v = to_skate(v, s.meters_per_unit).to_array();
        s.call(move |w| {
            w.session.set_velocity(v);
            Ok(())
        })?;
        Ok(0)
    })();
    report(done, -1)
}

/// A host vehicle hit the skater: Skate's own vehicle bail, with `velocity`
/// (host units per second, host space) added to the body and the board (or
/// `board_velocity` to the board, when not null), spinning at `spin` (rad/s,
/// host space; null: a tumble about the push), starting `lift` host units
/// higher (onto a car's hood).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_knock(
    session: *mut SkSession,
    velocity: *const f32,
    spin: *const f32,
    lift: f32,
    board_velocity: *const f32,
) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let v = Vec3::from_slice(unsafe { slice(velocity, 3) }?);
        let w = if spin.is_null() { None } else { Some(Vec3::from_slice(unsafe { slice(spin, 3) }?)) };
        let b = if board_velocity.is_null() { None } else { Some(Vec3::from_slice(unsafe { slice(board_velocity, 3) }?)) };
        if !v.is_finite() || w.is_some_and(|w| !w.is_finite()) || b.is_some_and(|b| !b.is_finite()) || !lift.is_finite() {
            return Err("velocity, spin, lift or board velocity is not finite".into());
        }
        let mpu = s.meters_per_unit;
        let v = to_skate(v, mpu).to_array();
        let w = w.map(|w| to_skate(w, 1.0).to_array()); // an axis: turned, not scaled
        let b = b.map(|b| to_skate(b, mpu).to_array());
        let lift = lift * mpu;
        s.call(move |worker| {
            worker.session.knock(v, w, lift, b);
            Ok(())
        })?;
        Ok(0)
    })();
    report(done, -1)
}

/// Advances the engine by `dt` seconds of host time, reading the Xbox pad
/// itself. Returns how many fixed engine steps ran (0 is normal on fast
/// frames); the pose updates whenever that is above 0.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_update(session: *mut SkSession, dt: f32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let dt = if dt.is_finite() { dt.clamp(0., 0.1) } else { 0. };
        let dt = (dt + std::mem::take(&mut s.pending_dt)).min(MAX_BACKLOG_SECONDS);
        let stepped = s.call(move |w| w.update(dt, false))?;
        let steps = s.keep(stepped)?;
        Ok(steps + std::mem::take(&mut s.unreported))
    })();
    report(done, -1)
}

/// `sk_update` without waiting for it: takes the results of the update the
/// last call started, then starts the next one on the engine thread.
/// During a wipeout, keep drawing the last completed pose if the physics
/// update is still running, and send the elapsed time with the next job.
/// Returns the completed step count, which can be zero.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_update_async(session: *mut SkSession, dt: f32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let dt = if dt.is_finite() { dt.clamp(0., 0.1) } else { 0. };
        let dt = (dt + std::mem::take(&mut s.pending_dt)).min(MAX_BACKLOG_SECONDS);
        let completed = if is_wipeout(s.snapshot.feedback.state) {
            match s.inflight.take() {
                Some(answer) => match answer.try_recv() {
                    Ok(result) => s.keep(result?)?,
                    Err(mpsc::TryRecvError::Empty) => {
                        s.inflight = Some(answer);
                        s.pending_dt = dt;
                        return Ok(std::mem::take(&mut s.unreported));
                    }
                    Err(mpsc::TryRecvError::Disconnected) => return Err(crashed()),
                },
                None => 0,
            }
        } else {
            s.settle()?
        };
        let steps = completed + std::mem::take(&mut s.unreported);
        let jobs = s.jobs.as_ref().ok_or("the session is closed")?;
        let (reply, answer) = mpsc::sync_channel(1);
        jobs.send(Box::new(move |w| {
            let _ = reply.send(w.update(dt, true));
        }))
        .map_err(|_| crashed())?;
        s.inflight = Some(answer);
        Ok(steps)
    })();
    report(done, -1)
}

/// Runs exactly one fixed engine step with the given pad state, instead of
/// reading the pad. For keyboard-driven input, replays and testing.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_step(session: *mut SkSession, controls: *const SkControls) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let c = *unsafe { controls.as_ref() }.ok_or("controls is null")?;
        let pose = s.call(move |w| {
            w.install_built()?;
            let mut input = Controls { buttons: c.buttons, triggers: c.triggers, left: c.left, right: c.right };
            if let Some(steer) = w.take_tow() {
                input.left[0] = (steer.clamp(-1., 1.) * 32767.) as i16;
                input.left[1] = 0;
                input.buttons &= !(0x0200 | 0x1000 | 0x2000); // as InputFrame::skitch_filter: RB, A, B
            }
            w.session.collect_marker_time(1. / 60.); // one fixed step of the marker's hold timer
            w.apply_character_input();
            w.session.tick(input)?;
            w.track.tick(&mut w.session, w.meters_per_unit);
            Ok(w.session.pose())
        })?;
        s.previous = None;
        s.fraction = None;
        s.unpublished = false;
        s.pending_dt = 0.;
        s.store(&pose, None, 1.0)?;
        s.latest = Some(pose);
        Ok(1)
    })();
    report(done, -1)
}

/// Changes the physics difficulty ("easy", "normal" or "hardcore") right
/// away, keeping the board, the trick under way and the equipment.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_set_difficulty(session: *mut SkSession, difficulty: *const c_char) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let name = unsafe { optional_name(difficulty) }.ok_or("difficulty is null")?;
        s.call(move |w| w.session.set_difficulty(&name))?;
        Ok(0)
    })();
    report(done, -1)
}

/// Skate 3's camera option: nonzero for Low (the older games' "OG" camera),
/// zero for High (Skate 3's default).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_set_camera(session: *mut SkSession, low: c_int) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        s.call(move |w| {
            w.session.set_camera_low(low != 0);
            Ok(())
        })?;
        Ok(0)
    })();
    report(done, -1)
}

/// Skate 3's stance (SanAnskateas): nonzero goofy (right foot forward), zero
/// regular (left foot forward). Call while not skating (Skate 3 only changes
/// it in its profile); it lasts until changed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_set_stance(session: *mut SkSession, goofy: c_int) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        s.call(move |w| {
            w.session.set_stance(goofy != 0);
            Ok(())
        })?;
        Ok(0)
    })();
    report(done, -1)
}

/// Authored Skate posture: 1 Stiff, 2 Slouch, 3 Buff. Profile changes preserve
/// playback time and excluded motions; applied through the host pause menu.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_set_posture(session: *mut SkSession, profile: c_int) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        if !(1..=3).contains(&profile) { return Err("posture must be 1, 2, or 3".into()); }
        s.call(move |w| w.session.set_posture(profile as u32))?;
        Ok(0)
    })();
    report(done, -1)
}

/// Skate 3's truck tightness: 0 loosest to 1 tightest (Skate 3's own default
/// is 0.7). Applies on the next engine step.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_set_trucks(session: *mut SkSession, tightness: f32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        if !tightness.is_finite() {
            return Err("tightness must be a number".into());
        }
        s.call(move |w| {
            w.session.set_truck_tightness(tightness.clamp(0.0, 1.0));
            Ok(())
        })?;
        Ok(0)
    })();
    report(done, -1)
}

/// Supplies the four D-pad assignments and button edges to the character gesture graph.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_set_character_gestures(
    session: *mut SkSession, selections: *const u8, held: u8, pressed: u8, neutral: c_int,
) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let selections: [u8; 4] = unsafe { slice(selections, 4) }?.try_into().unwrap();
        if selections.iter().any(|&id| id >= 37) {
            return Err("invalid character gesture selection".into());
        }
        let mut input = s.character.lock().unwrap_or_else(|e| e.into_inner());
        input.selections = selections;
        input.held = held & 0x0f;
        input.pressed |= pressed & 0x0f;
        input.neutral = neutral != 0;
        Ok(0)
    })();
    report(done, -1)
}

/// The last published gesture, or -1 while no gesture is active.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_character_gesture(session: *mut SkSession) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        Ok(s.snapshot.character.map_or(-1, |id| id as c_int))
    })();
    report(done, -1)
}

/// Reads a completed snapshot; never waits for an in-flight step.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_character_state(session: *mut SkSession, out: *mut SkCharacterState) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let out = unsafe { out.as_mut() }.ok_or("character state output is null")?;
        *out = s.snapshot.character_state;
        Ok(0)
    })();
    report(done, -1)
}

/// Pad input the host takes for itself, from the next update that reads the
/// pad (`sk_update`, `sk_update_async`). Flags: 1 = aiming a gun: Skate
/// doesn't see RB, LB or the right stick, and RT works as RB (the plant).
/// 0 gives everything back. Doesn't wait for a step under way.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_set_input_filter(session: *mut SkSession, flags: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        s.filter.store(flags, Ordering::Relaxed);
        Ok(0)
    })();
    report(done, -1)
}

/// Skitching: holds the skater onto a moving vehicle (SanAnskateas). Each
/// engine step pulls the board toward `velocity` (host units/s) plus `gain`
/// (1/s) x its distance from `target` (host space; horizontal only), by at
/// most `max_accel` (host units/s^2: the grip), the skater with it, and
/// steers the board along `heading` (host direction). Call each host frame
/// while held (it isn't waited on); `target` null lets go.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_set_tow(
    session: *mut SkSession,
    target: *const f32,
    velocity: *const f32,
    heading: *const f32,
    gain: f32,
    max_accel: f32,
) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let tow = if target.is_null() {
            None
        } else {
            let mpu = s.meters_per_unit;
            let p = Vec3::from_slice(unsafe { slice(target, 3) }?);
            let v = Vec3::from_slice(unsafe { slice(velocity, 3) }?);
            let h = Vec3::from_slice(unsafe { slice(heading, 3) }?);
            if !(p.is_finite() && v.is_finite() && h.is_finite() && gain.is_finite() && max_accel.is_finite()) {
                return Err("tow target, velocity, heading, gain or grip is not finite".into());
            }
            Some(Tow {
                target: to_skate(p, mpu).to_array(),
                velocity: to_skate(v, mpu).to_array(),
                heading: to_skate(h, 1.0).normalize_or_zero().to_array(),
                gain,
                max_accel: max_accel * mpu,
            })
        };
        *s.tow.lock().map_err(|_| "the tow lock was poisoned")? = tow;
        Ok(0)
    })();
    report(done, -1)
}

/// Drops any held input, e.g. while a host menu is open.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_suspend_input(session: *mut SkSession) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        s.call(|w| {
            w.accumulated = 0.;
            {
                let mut input = w.character.lock().unwrap_or_else(|e| e.into_inner());
                input.held = 0;
                input.pressed = 0;
                input.neutral = false;
            }
            w.session.suspend_input();
            Ok(())
        })?;
        Ok(0)
    })();
    report(done, -1)
}

/// The engine's fixed step length in seconds, or -1 on failure.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_period(session: *mut SkSession) -> f32 {
    let done = (|| -> Result<f32, String> {
        let s = unsafe { handle(session) }?;
        s.call(|w| Ok(w.session.period()))
    })();
    report(done, -1.)
}

/// Replays (SanAnskateas, user 2026-10-12: Skate 3's replay editor, 30 s):
/// the engine keeps its camera's view of the last 30 s of ticks. The first
/// recorded tick and how many (SkPose.tick numbers the same ticks).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_replay_span(session: *mut SkSession, first_tick: *mut u64, ticks: *mut u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let (first, n) = s.call(|w| Ok(w.session.replay_span()))?;
        if let Some(out) = unsafe { first_tick.as_mut() } {
            *out = first;
        }
        if let Some(out) = unsafe { ticks.as_mut() } {
            *out = n as u32;
        }
        Ok(0)
    })();
    report(done, -1)
}

/// The camera of every recorded tick, oldest first, filmed by `camera`: 0
/// the gameplay camera as it was, 1-4 Skate 3's replay cameras
/// (replay01..04_cameragraph: left, top, right, reverse ground shots with
/// their air and wipeout shots) run over the recording. Writes up to `max`;
/// returns how many there are, or -1. Cameras 1-4 take tens of ms: call it
/// when a replay opens or its camera changes, not every frame.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_replay_cameras(session: *mut SkSession, camera: c_int, out: *mut SkReplayCamera, max: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        if camera < 0 {
            return Err("camera must be 0-4".into());
        }
        let frames = s.call(move |w| w.session.replay_cameras(camera as u32))?;
        let n = frames.len().min(max as usize);
        if n > 0 {
            if out.is_null() {
                return Err("out is null".into());
            }
            let mpu = s.meters_per_unit;
            let b = basis();
            let out = unsafe { std::slice::from_raw_parts_mut(out, n) };
            for (o, f) in out.iter_mut().zip(&frames) {
                *o = SkReplayCamera {
                    tick: f.tick,
                    position: from_skate(Vec3::from_array(f.position), mpu).to_array(),
                    forward: b.transform_vector3(Vec3::from_array(f.basis[2])).normalize().to_array(),
                    up: b.transform_vector3(Vec3::from_array(f.basis[1])).normalize().to_array(),
                    fov: f.fov_degrees,
                };
            }
        }
        Ok(frames.len() as c_int)
    })();
    report(done, -1)
}

/// Forgets the replay recording (the skater was put somewhere else).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_replay_clear(session: *mut SkSession) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        s.call(|w| {
            w.session.replay_clear();
            Ok(())
        })?;
        Ok(0)
    })();
    report(done, -1)
}

/// Tells the Skate camera the host window's width / height.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_set_aspect_ratio(session: *mut SkSession, aspect_ratio: f32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        s.call(move |w| {
            w.session.set_aspect_ratio(aspect_ratio);
            Ok(())
        })?;
        Ok(0)
    })();
    report(done, -1)
}

/// Copies the latest pose into `out`. Fails until `sk_activate` has run.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_get_pose(session: *mut SkSession, out: *mut SkPose) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let out = unsafe { out.as_mut() }.ok_or("out is null")?;
        if (s.unpublished || s.fraction.is_some()) && let Some(pose) = s.latest.take() {
            let previous = s.previous.take();
            let result = s.store(&pose, previous.as_ref().filter(|_| s.fraction.is_some()), s.fraction.unwrap_or(1.0));
            s.latest = Some(pose);
            s.previous = previous;
            result?;
            s.unpublished = false;
        }
        *out = s.pose.ok_or("no pose yet: call sk_activate first")?;
        Ok(0)
    })();
    report(done, -1)
}

/// Copies up to `max_bones` bone matrices (16 floats each, column-major, in
/// Skate's skater space) into `out`. Returns how many were copied.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_get_bones(session: *mut SkSession, out: *mut f32, max_bones: u32) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let n = s.bones.len().min(max_bones as usize);
        if n > 0 {
            if out.is_null() {
                return Err("out is null".into());
            }
            let out = unsafe { std::slice::from_raw_parts_mut(out, n * 16) };
            for (dst, bone) in out.chunks_exact_mut(16).zip(&s.bones) {
                dst.copy_from_slice(bone);
            }
        }
        Ok(n as c_int)
    })();
    report(done, -1)
}

/// Name of bone `index`, or null if out of range. Valid until the session
/// is freed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_bone_name(session: *mut SkSession, index: u32) -> *const c_char {
    let Some(s) = (unsafe { session.as_ref() }) else {
        return std::ptr::null();
    };
    s.c_names
        .get(index as usize)
        .map_or(std::ptr::null(), |n| n.as_ptr())
}

/// The skater's current state name (e.g. riding, grinding, bailing). Valid
/// until the next update.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_state(session: *mut SkSession) -> *const c_char {
    match unsafe { session.as_ref() } {
        Some(s) => s.state.as_ptr(),
        None => c"".as_ptr(),
    }
}

/// Which XInput pad (0-3) `sk_update` last read, or -1 if none is connected.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_controller(session: *mut SkSession) -> c_int {
    unsafe { session.as_ref() }.map_or(-1, |s| s.controller)
}

/// The skater's state for skateboard sounds, as of the last engine step
/// (velocities in host units per second, host space).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_feedback(session: *mut SkSession, out: *mut SkFeedback) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let out = unsafe { out.as_mut() }.ok_or("out is null")?;
        *out = s.snapshot.feedback;
        Ok(0)
    })();
    report(done, -1)
}

/// Skate 3's own trick recognition and scoring (lines, multiplier, totals).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_score(session: *mut SkSession, out: *mut SkScore) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let out = unsafe { out.as_mut() }.ok_or("out is null")?;
        *out = s.snapshot.score;
        Ok(0)
    })();
    report(done, -1)
}

/// The session marker menu (shown while LB is held).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_marker(session: *mut SkSession, out: *mut SkMarker) -> c_int {
    let done = (|| -> Result<c_int, String> {
        let s = unsafe { handle(session) }?;
        let out = unsafe { out.as_mut() }.ok_or("out is null")?;
        *out = s.snapshot.marker;
        Ok(0)
    })();
    report(done, -1)
}

/// Why the last failing call on this thread failed.
#[unsafe(no_mangle)]
pub extern "C" fn sk_last_error() -> *const c_char {
    LAST_ERROR.with(|last| last.borrow().as_ptr())
}

/// The engine's next diagnostic note (skate-core `notes`: e.g. a guard
/// caught a NaN skeleton frame, and which input was bad), copied into `out`
/// (NUL-terminated, cut to `max` bytes). Returns its length, 0 when none.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn sk_take_note(out: *mut c_char, max: u32) -> c_int {
    if out.is_null() || max == 0 {
        return 0;
    }
    let Some(note) = skate_core::notes::take() else { return 0 };
    let bytes = note.as_bytes();
    let n = bytes.len().min(max as usize - 1);
    unsafe {
        std::ptr::copy_nonoverlapping(bytes.as_ptr(), out as *mut u8, n);
        *out.add(n) = 0;
    }
    n as c_int
}
