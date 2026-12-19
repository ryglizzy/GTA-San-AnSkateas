use super::{GamePhysics, PlayerControls, SkaterRuntime};
use crate::{camera::CameraRuntime, graph_runtime::StockGraphs, input::ControllerInput};
use bevy::prelude::*;
use skate_data::skate_map::{Collision, Geometry, Rail, SkateMap};
use std::path::Path;

/// Opt-in local asset verification, excluded from normal game builds.
#[cfg(feature = "character-gesture-self-test")]
pub fn verify_character_gesture_variants(root: &Path) {
    crate::graph_host::motion_character_gesture::verify_stock_hand_variants(root);
}

#[derive(Clone, Copy, Default)]
pub struct Controls {
    pub buttons: u16,
    pub triggers: [u8; 2],
    pub left: [i16; 2],
    pub right: [i16; 2],
}
pub struct Session {
    physics: GamePhysics,
    skater: SkaterRuntime,
    controls: PlayerControls,
    character_held: u8,
    character_pressed: u8,
    graphs: StockGraphs,
    input: ControllerInput,
    camera: CameraRuntime,
    markers: crate::session_marker::Runtime,
    /// SanAnskateas addition: skitching (see `Tow`).
    tow: Option<Tow>,
    tow_steer: f32,
    /// SanAnskateas addition: the last `REPLAY_SECONDS` of camera subject
    /// publications, for replays (see `replay_cameras`).
    replay: crate::camera::ReplayRecording,
    root: std::path::PathBuf,
    requested_push_speed: f32,
    requested_push_power: f32,
}
/// SanAnskateas addition: how far back a replay goes (user 2026-10-12: 30 s,
/// Skate 3's own footage limit).
pub const REPLAY_SECONDS: f32 = 30.0;
/// SanAnskateas addition: a replay tick's camera (Skate space).
pub use crate::camera::ReplayCamera;
/// SanAnskateas addition: the host holds the skater onto a moving vehicle
/// (skitching). Each step the board's horizontal velocity is pulled toward
/// `velocity` plus `gain` x the deck's distance from `target` (Skate
/// space), by at most `max_accel` m/s^2 (the grip), and the same change goes
/// to every skater body (his balance carries on as on a moving floor). The
/// board is steered along `heading` through the stick (`tow_steer`).
/// SanAnskateas addition: stick x per radian of board-to-vehicle heading
/// error while skitching (offline tow.c: negative steers toward it; env
/// `SK_TOW_STEER` overrides).
fn tow_steer_gain() -> f32 {
    static V: std::sync::OnceLock<f32> = std::sync::OnceLock::new();
    *V.get_or_init(|| std::env::var("SK_TOW_STEER").ok().and_then(|s| s.parse().ok()).unwrap_or(-2.0))
}
fn tow_env(name: &str, default: f32) -> f32 {
    std::env::var(name).ok().and_then(|s| s.parse().ok()).filter(|v: &f32| v.is_finite()).unwrap_or(default)
}
/// SanAnskateas addition: the tow's own turn, rad/s of spin per radian of
/// heading error (env `SK_TOW_YAW`), changed by at most `tow_yaw_accel`
/// rad/s^2 (`SK_TOW_YAW_ACCEL`), up to `tow_yaw_max` rad/s (`SK_TOW_YAW_MAX`).
fn tow_yaw_gain() -> f32 {
    static V: std::sync::OnceLock<f32> = std::sync::OnceLock::new();
    *V.get_or_init(|| tow_env("SK_TOW_YAW", 8.0))
}
fn tow_yaw_accel() -> f32 {
    static V: std::sync::OnceLock<f32> = std::sync::OnceLock::new();
    *V.get_or_init(|| tow_env("SK_TOW_YAW_ACCEL", 40.0))
}
fn tow_yaw_max() -> f32 {
    static V: std::sync::OnceLock<f32> = std::sync::OnceLock::new();
    *V.get_or_init(|| tow_env("SK_TOW_YAW_MAX", 6.0))
}
#[derive(Clone, Copy, Debug)]
pub struct Tow {
    pub target: [f32; 3],
    pub velocity: [f32; 3],
    pub heading: [f32; 3],
    pub gain: f32,
    pub max_accel: f32,
}
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum BoardPoseMode {
    Riding,
    GroundGrab,
    AirGrab,
    Carrying,
    Free,
}
impl BoardPoseMode {
    pub fn is_grab(self) -> bool { matches!(self, Self::GroundGrab | Self::AirGrab) }
}

pub struct Pose {
    pub leading_foot_key: u32,
    pub root: Mat4,
    pub bones: Vec<Mat4>,
    pub names: Vec<String>,
    pub camera: Option<(Vec3, Mat3, f32)>,
    pub velocity: Vec3,
    pub tick: u64,
    pub state: String,
    pub board_mode: BoardPoseMode,
    /// Render-only identity of the native main animation, for host pose fitting.
    pub animation: Option<String>,
    /// Read-only normalized main-tree playback time for render contact release.
    pub animation_phase: f32,
    /// Native IK contact weights; render adapters must not plant a lifted foot.
    pub foot_support: [f32; 2],
    pub grab_hands: [bool;2],
    pub push_contact: Option<usize>,
    pub push_active: bool,
    /// Anatomical foot and the native surface plane when a plant trick is active.
    pub ground_plant: Option<(usize, Vec3, Vec3, f32)>,
}
/// SanAnskateas addition: the score HUD's view of the last tick (see `Session::score`).
pub use crate::scoring_runtime::View as ScoreView;
/// SanAnskateas addition: what a host's skateboard sounds follow, read
/// after a tick, in Skate space (Y up, metres).
#[derive(Clone, Copy, Debug, Default)]
pub struct Feedback {
    /// PhysicalStateId: 100s riding, 200s air, 300 bail, 400s grinds,
    /// 500s off the board, 600s plants, 700s other.
    pub state: u32,
    /// Wheels touching the ground (0-4).
    pub wheels: u32,
    /// Strongest closing speed against this tick's board contacts (m/s).
    pub closing_speed: f32,
    pub board_velocity: [f32; 3],
    pub board_spin: [f32; 3],
    pub rider_velocity: [f32; 3],
    /// The last landing as Skate 3 grades it (CalcLandingQuality): 0 none
    /// yet, 1 clean (straight), 2 okay (a little off), 3 sketchy (landed
    /// sideways or spinning and had to be saved).
    pub landing_grade: u32,
    /// How hard the foot brake is on (0-1, the animation's brake attribute).
    pub brake: f32,
}
/// Diagnostic publication only; does not choose gesture or board behavior.
#[derive(Clone, Copy, Debug)]
pub struct CharacterState {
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
/// SanAnskateas addition: the session marker menu (held LB) as Skate 3's
/// PlayerUI shows it.
#[derive(Clone, Copy, Debug, Default)]
pub struct MarkerView {
    pub visible: bool,
    pub can_place: bool,
    pub can_return: bool,
    pub progress: f32,
}
impl Session {
    pub fn new(
        root: &Path,
        triangles: Vec<[[f32; 3]; 3]>,
        rails: Vec<Vec<[f32; 3]>>,
        spawn: [f32; 3],
        heading: f32,
    ) -> Result<Self, String> {
        Self::with_difficulty(root, triangles, rails, spawn, heading, "easy")
    }
    /// SanAnskateas addition: `new` with a chosen physics difficulty ("easy",
    /// "normal" or "hardcore"; Skate 3's own default is normal).
    pub fn with_difficulty(
        root: &Path,
        triangles: Vec<[[f32; 3]; 3]>,
        rails: Vec<Vec<[f32; 3]>>,
        spawn: [f32; 3],
        heading: f32,
        difficulty: &str,
    ) -> Result<Self, String> {
        let difficulty = crate::difficulty::Difficulty::parse(difficulty)?;
        let started = std::time::Instant::now();
        eprintln!("IW4L_SKATE_LOAD begin");
        skate_data::input_config::StockGameplayConfig::load(root).map_err(|e| e.to_string())?;
        let assets = skate_data::GameAssets::load(root).map_err(|e| e.to_string())?;
        let graphs = StockGraphs::load(root, &assets)?;
        let map = collision_map(triangles, rails, spawn, heading);
        eprintln!("IW4L_SKATE_LOAD graphs {}ms", started.elapsed().as_millis());
        let physics = GamePhysics::load_with_difficulty(root, Some(&map), difficulty)?;
        eprintln!(
            "IW4L_SKATE_LOAD physics {}ms",
            started.elapsed().as_millis()
        );
        let skater = SkaterRuntime::load(root, &graphs, &physics, difficulty.key())?;
        eprintln!("IW4L_SKATE_LOAD skater {}ms", started.elapsed().as_millis());
        let replay_ticks = (REPLAY_SECONDS / physics.period().as_secs_f32()).ceil() as usize + 1;
        Ok(Self {
            replay: crate::camera::ReplayRecording::new(replay_ticks),
            root: root.to_path_buf(),
            requested_push_speed: 1.0,
            requested_push_power: 1.0,
            physics,
            skater,
            controls: PlayerControls::load(root)?,
            character_held: 0,
            character_pressed: 0,
            graphs,
            input: ControllerInput::default(),
            camera: CameraRuntime::load(root)?,
            markers: crate::session_marker::Runtime::load(root)?,
            tow: None,
            tow_steer: 0.0,
        })
    }
    /// A builder for collision to swap in later, usable on another thread.
    pub fn collision_builder(&self) -> CollisionBuilder {
        CollisionBuilder {
            material: self.physics.floor_material(),
        }
    }
    /// Swaps in collision built by `collision_builder`: the world the skater
    /// rides, climbs and grinds from the next tick.
    pub fn install_collision(&mut self, prepared: PreparedCollision) -> Result<(), String> {
        self.physics
            .install_world(prepared.world, std::sync::Arc::clone(&prepared.grind))?;
        self.skater.trajectory.bind_grind_world(prepared.grind);
        Ok(())
    }
    pub fn period(&self) -> f32 {
        self.physics.period().as_secs_f32()
    }
    pub fn set_aspect_ratio(&mut self, aspect_ratio: f32) {
        if aspect_ratio.is_finite() && aspect_ratio > 0. {
            self.camera.set_aspect_ratio(aspect_ratio);
        }
    }
    /// Eagerly decode immutable animation banks before a map is ready.
    pub fn preload(root: &Path) -> Result<(), String> {
        crate::skater_animation::AnimationSource::load(root).map(|_| ())
    }
    /// Reuse the complete world and animation session. The original teleport path
    /// resets physical bodies and animation state at the new MW2 position.
    pub fn activate(&mut self, spawn: [f32; 3], heading: f32) -> Result<Pose, String> {
        self.input = ControllerInput::default();
        self.markers.suspend();
        if self.physics.ticks == 0 {
            self.tick(Controls::default())?;
        }
        let mut transform = Mat4::from_rotation_translation(
            Quat::from_rotation_y(heading),
            Vec3::from_array(spawn),
        )
        .to_cols_array_2d();
        transform[3][3] = 0.;
        self.skater.travel_to(transform)?;
        for _ in 0..4 {
            self.tick(Controls::default())?;
        }
        self.input = ControllerInput::default();
        Ok(self.pose())
    }
    /// SanAnskateas addition: gives the board and the skater's body a
    /// starting velocity (Skate space, m/s), so a host character's momentum
    /// carries onto the board. Call right after `activate`; the wheels spin
    /// up through their ground contacts.
    pub fn set_velocity(&mut self, velocity: [f32; 3]) {
        let v = skate_core::math::Vector3::new(velocity[0], velocity[1], velocity[2]);
        for body in self.physics.board.bodies_mut() {
            body.rates.linear_velocity = v;
        }
        for body in self.skater.skeleton.bodies_mut() {
            body.rates.linear_velocity = v;
        }
    }
    /// SanAnskateas addition: a host vehicle hit the skater (moving host cars
    /// aren't in Skate's world). It becomes Skate's ordinary bail, from
    /// whatever he was doing: during the next tick his vehicle-contact
    /// wipeout request (7) is filed where the state checks file theirs, and
    /// once the bail begins his ragdoll and board get his motion plus
    /// `velocity` (Skate space, m/s), spinning at `spin` (rad/s; he tumbles
    /// freely until he first touches something), or by default tumbling a
    /// little about the push's sideways axis, `lift` metres higher (onto a
    /// car's hood). The board gets `board` added instead when given. If no
    /// bail follows (on foot), Skate's vehicle ejection throws him instead;
    /// that one starts the ragdoll from the standing pose, which held him
    /// stiff (arms down, legs straight) all through the flight.
    pub fn knock(&mut self, velocity: [f32; 3], spin: Option<[f32; 3]>, lift: f32, board: Option<[f32; 3]>) {
        self.skater.wipeout_state.knock = Some(super::wipeout_states::PendingKnock {
            push: velocity,
            spin,
            lift: lift.max(0.0),
            board,
            ticks: 0,
        });
    }
    pub fn collect(&mut self, frame: InputFrame, dt: f32) {
        self.input.collect(frame.samples);
        self.markers.collect_time(f64::from(dt));
    }
    /// SanAnskateas addition: changes the physics difficulty ("easy",
    /// "normal" or "hardcore") right away. Every mode's settings are loaded
    /// up front and the physics picks them by mode each tick, so the board,
    /// the trick under way and the equipment carry on.
    pub fn set_difficulty(&mut self, difficulty: &str) -> Result<(), String> {
        self.physics.set_difficulty(crate::difficulty::Difficulty::parse(difficulty)?);
        self.apply_push_tuning();
        Ok(())
    }
    /// SanAnskateas addition: the skater's stance, Skate 3's profile setting
    /// ("Regular stance leads with the left foot, goofy leads with the
    /// right"), through its own profile edit (`set_customisation`: the natural
    /// stance and the animation's mirror). The port started him goofy.
    pub fn set_stance(&mut self, goofy: bool) {
        self.skater.animation.set_customisation(u32::from(goofy), 0);
    }
    /// Authored additive posture profile, selected by the host pause menu.
    pub fn set_posture(&mut self, profile: u32) -> Result<(), String> {
        self.skater.animation.motion.animation.set_posture_profile(profile)
    }
    /// SanAnskateas addition: Skate 3's camera option, Low (the older games'
    /// "OG" camera) or High (Skate 3's default).
    pub fn set_camera_low(&mut self, low: bool) {
        self.physics.camera_type = if low { 0 } else { 1 };
    }
    /// SanAnskateas addition: Skate 3's truck tightness, 0 loosest to 1
    /// tightest (Skate 3's stock setting is 0.7). Read by the steering and
    /// speed-wobble every tick.
    pub fn set_truck_tightness(&mut self, tightness: f32) {
        self.physics.set_truck_tightness(tightness);
    }
    pub fn truck_tightness(&self) -> f32 {
        self.physics.truck_tightness()
    }
    /// SanAnskateas addition: scales the push top speed (MaxPushableSpeed,
    /// 8.5 m/s) and each kick's target speed through the mashup's trainer
    /// tuning; the camera's "at pushable speed" test follows it.
    pub fn set_push_speed(&mut self, scale: f32) {
        self.requested_push_speed = scale;
        self.apply_push_tuning();
    }
    /// SanAnskateas addition: scales how much speed one kick can add
    /// (MaxPushDVStart/End) through the mashup's trainer tuning.
    pub fn set_push_power(&mut self, scale: f32) {
        self.requested_push_power = scale;
        self.apply_push_tuning();
    }
    fn apply_push_tuning(&mut self) {
        // Hardcore uses the authored push speed/impulse, including when the
        // mode changes live. Other modes retain the host's requested tuning.
        let hardcore = self.physics.difficulty_index() == 2;
        let speed = if hardcore { 1.0 } else { self.requested_push_speed };
        self.physics.trainer.push_speed = speed;
        self.physics.trainer.push_power = if hardcore { 1.0 } else { self.requested_push_power };
        self.skater.ground.set_push_speed(speed);
    }
    /// SanAnskateas addition: a host stepping the engine itself (`tick`)
    /// gives the session marker's hold timer its time this way.
    pub fn collect_marker_time(&mut self, dt: f32) {
        self.markers.collect_time(f64::from(dt));
    }
    /// Host directions use the Xbox D-pad bit order: Up, Down, Left, Right.
    pub fn set_character_input(&mut self, selections: [u8; 4], held: u8, pressed: u8) {
        self.physics.set_gesture_preferences(Some(selections.map(u32::from)));
        self.character_held = held;
        self.character_pressed = pressed;
    }
    pub fn character_gesture(&self) -> Option<u32> {
        self.skater.animation.motion.gesture_publication.map(|gesture| gesture.gesture)
    }
    pub fn character_state(&self) -> CharacterState {
        let motion = &self.skater.animation.motion;
        let [stage, hands, direction] = motion.gesture_phase();
        let channels = ["GestureBoth", "GestureRight", "GestureLeft", "RetrieveBoard", "Shove", "WipeoutPushOff"]
            .iter().enumerate().fold(0, |mask, (i, name)| mask | (u32::from(motion.animation.channels.has(name)) << i));
        let intents = &motion.animation.motion_intents;
        let mut flags = ["OB_Mount", "OB_Dismount", "ForceBrake"]
            .iter().enumerate().fold(0, |mask, (i, name)| mask | (u32::from(intents.contains_key(name)) << i));
        if let Some(p) = motion.gesture_physical {
            flags |= u32::from(p.suppress_up) << 3;
            flags |= u32::from(p.force_brake_bypass) << 4;
            flags |= u32::from(p.ground321) << 5;
            flags |= u32::from(p.state_offboard75) << 6;
        }
        CharacterState {
            state: self.skater.player_state.current() as u32,
            filtered_state: motion.condition_inputs.physical_state.as_ref().map_or(u32::MAX, |s| s.category),
            board_held: u32::from(self.skater.player_input.physical.off_board.flag_311 != 0),
            busy_hands: motion.hand_services.busy_hands,
            channels, flags, end_calls: motion.gesture_end_calls,
            gesture: self.character_gesture().map_or(-1, |id| id as i32),
            stage, hands, direction,
        }
    }
    pub fn suspend_input(&mut self) {
        self.character_held = 0;
        self.character_pressed = 0;
        self.skater.animation.motion.end_gesture_channels();
        self.input = ControllerInput::default();
        self.markers.suspend();
    }
    pub fn advance(&mut self) -> Result<(), String> {
        self.input.publish_actions();
        self.advance_published()
    }
    /// SanAnskateas addition: starts, updates (call each host frame) or ends
    /// (None) skitching; see `Tow`.
    pub fn set_tow(&mut self, tow: Option<Tow>) {
        self.tow = tow.filter(|t| {
            t.target.iter().chain(&t.velocity).chain(&t.heading).all(|v| v.is_finite()) && t.gain.is_finite() && t.max_accel.is_finite()
        });
    }
    /// SanAnskateas addition: while skitching, the stick x (-1..1) that turns
    /// the board along the vehicle; the host puts it in the input it sends.
    pub fn tow_steer(&self) -> Option<f32> {
        self.tow.map(|_| self.tow_steer)
    }
    /// SanAnskateas addition: one step of the tow (see `Tow`).
    fn apply_tow(&mut self, t: Tow) {
        use skate_core::physics::board::BodyId;
        let dt = self.period();
        let deck = &self.physics.board.bodies()[BodyId::Deck.index()].rates;
        let (p, v) = (deck.position, deck.linear_velocity);
        let want = [t.velocity[0] + (t.target[0] - p.x) * t.gain, t.velocity[2] + (t.target[2] - p.z) * t.gain];
        let mut dv = [want[0] - v.x, want[1] - v.z];
        let size = dv[0].hypot(dv[1]);
        let limit = t.max_accel * dt;
        if size > limit && size > 0.0 {
            dv = dv.map(|d| d * (limit / size));
        }
        // The board's long axis (deck basis z), turned to point along the
        // vehicle; the stick turns it by the angle between (Skate y is up).
        let axis = deck.basis.columns[2];
        let (mut ax, mut az) = (axis[0], axis[2]);
        let (hx, hz) = (t.heading[0], t.heading[2]);
        if ax * hx + az * hz < 0.0 {
            ax = -ax;
            az = -az;
        }
        // Positive: the heading is round from the axis about +y.
        let angle = (az * hx - ax * hz).atan2(ax * hx + az * hz);
        self.tow_steer = (angle * tow_steer_gain()).clamp(-1.0, 1.0);
        // Skate's own steering can't turn the board as fast as a car turns
        // (offline: 0.6 rad/s at 12 m/s, 0.3 at 20 lost it whatever the stick
        // did), so the tow also turns board and skater together toward the
        // heading, as one rigid turn about the deck (wheels stay in line).
        let spin = deck.angular_velocity.y;
        let want_spin = (angle * tow_yaw_gain()).clamp(-tow_yaw_max(), tow_yaw_max());
        let dw = (want_spin - spin).clamp(-tow_yaw_accel() * dt, tow_yaw_accel() * dt);
        if !(dv[0].is_finite() && dv[1].is_finite() && dw.is_finite()) {
            return;
        }
        let bodies = self.physics.board.bodies_mut().iter_mut().chain(self.skater.skeleton.bodies_mut().iter_mut());
        for body in bodies {
            let r = body.rates.position;
            let (rx, rz) = (r.x - p.x, r.z - p.z);
            body.rates.linear_velocity.x += dv[0] + dw * rz;
            body.rates.linear_velocity.z += dv[1] - dw * rx;
            body.rates.angular_velocity.y += dw;
        }
    }
    fn advance_published(&mut self) -> Result<(), String> {
        if let Some(t) = self.tow {
            self.apply_tow(t);
        }
        let published = self.input.tick_input();
        self.markers
            .advance(&self.input, &self.physics, &mut self.skater);
        let mut actions = published.actions();
        self.controls.update_for_physics(
            &mut actions,
            &self.physics,
            &self.skater,
            &self.camera,
        )?;
        self.controls.publish_gestures(
            self.physics.animation_profile.physics_mode,
            self.skater.player_input.physical.state.state_16,
        );
        const HELD: [&str; 4] = ["GestureUpHeld", "GestureDownHeld", "GestureLeftHeld", "GestureRightHeld"];
        const START: [&str; 4] = ["GestureUpStart", "GestureDownStart", "GestureLeftStart", "GestureRightStart"];
        let pressed = std::mem::take(&mut self.character_pressed);
        for i in 0..4 {
            let mask = 1 << i;
            if self.character_held & mask != 0 {
                self.controls.action_intents.insert(HELD[i], 1.0);
            }
            if pressed & mask != 0 {
                self.controls.action_intents.insert(START[i], 1.0);
            }
        }
        super::frame::advance(
            &mut self.physics,
            &mut self.skater,
            &mut self.controls,
            &self.graphs,
            &mut actions,
            published.controller_available(),
            &mut self.camera,
        )?;
        self.replay.record(&self.camera); // SanAnskateas addition: replays
        Ok(())
    }
    /// SanAnskateas addition: the recording replays are made from: its first
    /// tick and how many ticks it holds (up to `REPLAY_SECONDS`).
    pub fn replay_span(&self) -> (u64, usize) {
        self.replay.span()
    }
    /// SanAnskateas addition: forgets the recording (e.g. the skater was put
    /// somewhere else: a replay starts there).
    pub fn replay_clear(&mut self) {
        self.replay.clear();
    }
    /// SanAnskateas addition: the camera of every recorded tick, filmed by
    /// `graph`: 0 the gameplay camera as it was, 1..=4 Skate 3's replay
    /// cameras (replay01..04_cameragraph) run afresh over the recording.
    /// Collision is the world the skater is in now.
    pub fn replay_cameras(&self, graph: u32) -> Result<Vec<ReplayCamera>, String> {
        if graph == 0 {
            return Ok(self.replay.game_cameras());
        }
        if graph > 4 {
            return Err(format!("no replay camera {graph} (1-4)"));
        }
        let runtime = self.camera.with_graph(&self.root, &format!("replay0{graph}_cameragraph.stategraph"))?;
        let environment = crate::camera::CameraGraphEnvironment {
            camera_type: self.physics.camera_type,
            on_road: false,
            ledge_left: false,
            ledge_right: false,
            volumes: Vec::new(),
        };
        let g = self.physics.settings.step.simulation.gravity_acceleration;
        self.replay.cameras(runtime, self.physics.settings.step.simulation.time_step, self.physics.world(),
            [g.x, g.y, g.z, 0.0], &environment)
    }
    /// Deterministic raw-packet entry point for playback/diagnostics.
    pub fn tick(&mut self, input: Controls) -> Result<(), String> {
        crate::input::sample(
            &mut self.input,
            skate_core::input::xbox::XboxState {
                buttons: input.buttons,
                triggers: input.triggers,
                left: input.left,
                right: input.right,
            },
        );
        self.advance_published()
    }
    pub fn pose(&self) -> Pose {
        use skate_core::player::state::PhysicalStateId::*;
        let state = self.skater.player_state.current();
        let processed = &self.skater.player_input.processed;
        let off_board = &self.skater.player_input.physical.off_board;
        let animation = self.skater.animation.motion.animation.current_name.as_deref().unwrap_or("");
        let grab_hands = [self.skater.animation_input.fields.flags2472 & 0x80 != 0,
                          self.skater.animation_input.fields.flags2472 & 0x100 != 0];
        let double_grab = animation.contains("BLEND_DBL") || animation.contains("GR_GRAB_N_DBL");
        let board_mode = match state {
            BipedGround | BipedAir | OffBoardPushing => {
                if off_board.flag_311 != 0 { BoardPoseMode::Carrying } else { BoardPoseMode::Free }
            }
            WipeoutGround | Sleeping | Nonspecific | Teleporting => BoardPoseMode::Free,
            PhysicsGround | GroundAnimation
                if processed.flags_2468 & (1 << 5) != 0 || double_grab || grab_hands.iter().any(|&hand| hand) => {
                // Ground grabs publish individual hand events too. They need
                // contact fitting, but must retain the native board-following
                // body pose rather than acquiring the airborne torso lean.
                BoardPoseMode::GroundGrab
            }
            PhysicsGround | GroundAnimation | PhysicsAir | KnownAir | PhysicsAirSecondary
                if processed.flags_2468 & (1 << 5) != 0 || (double_grab && !animation.ends_with("_OUT")) || grab_hands == [true, true] => {
                // The stock motion graph flags a grab, including no-foot variations.
                BoardPoseMode::AirGrab
            }
            _ => BoardPoseMode::Riding,
        };
        let v = self.physics.board.bodies()[skate_core::physics::board::BodyId::Deck.index()]
            .rates
            .linear_velocity;
        let plant = &self.skater.footplant;
        let boneless = &self.skater.boneless;
        let xyz = |v: [f32; 4]| Vec3::new(v[0], v[1], v[2]);
        let predicted_plant = |weight| plant.selected_toe.map(|toe| {
            (usize::from(toe == 19), xyz(plant.contact), xyz(plant.result.contact_normal), weight)
        });
        let ground_plant = match state {
            FootPlant if plant.flag_627 && plant.hit => predicted_plant(1.0),
            KnownAir if plant.requested && plant.candidate && plant.hit && plant.contact_time < 0.10 => {
                predicted_plant(0.85 * (1.0 - plant.contact_time / 0.10).clamp(0.0, 1.0))
            }
            Boneless if processed.flags_2480 & (1 << 13) == 0 => {
                Some((usize::from(boneless.right), xyz(boneless.anchor), Vec3::ZERO, 1.0))
            }
            _ => None,
        };
        let (push_active, push_contact, _, _) = self.push_state();
        Pose {
            leading_foot_key:
                self.skater.animation.checkpoint_stance(),
            root: crate::animation::native_matrix(
                self.skater.animated_skeleton.roots.animation_to_world,
            ),
            bones: self
                .skater
                .render_pose
                .iter()
                .map(|m| crate::animation::native_matrix(*m))
                .collect(),
            names: self.skater.animation.evaluator.frames.bone_names.clone(),
            camera: self.camera.frame.as_ref().map(|f| {
                (
                    Vec3::new(f.position[0], f.position[1], f.position[2]),
                    Mat3::from_cols_array_2d(&f.basis.columns),
                    f.field_of_view_degrees,
                )
            }),
            velocity: Vec3::new(v.x, v.y, v.z),
            tick: self.physics.ticks,
            state: format!("{state:?}"),
            board_mode,
            animation: self.skater.animation.motion.animation.current_name.clone(),
            animation_phase: self.skater.animation.motion.animation.current_time().ok()
                .zip(self.skater.animation.motion.animation.current_length().ok())
                .filter(|&(time, length)| time.is_finite() && length.is_finite() && length > 0.0)
                .map_or(0.0, |(time, length)| (time / length).clamp(0.0, 1.0)),
            grab_hands,
            push_contact,
            push_active,
            ground_plant,
            foot_support: core::array::from_fn(|i| {
                use skate_core::animation::foot_ik::status::Mode;
                let feet = &self.skater.foot_ik.state;
                let limb = &feet.limbs[i];
                if (board_mode == BoardPoseMode::Riding || board_mode.is_grab()) && feet.feet_enabled()
                    && limb.mode == Mode::OnDeck && feet.frames[i].within_contact_bounds
                {
                    limb.board_blend.clamp(0.0, 1.0)
                } else {
                    0.0
                }
            }),
        }
    }
    /// SanAnskateas addition: the wipeout checks that fired since the last
    /// call, a bit per Skate request number (2: the board hit something at
    /// speed, 0: the body did, 17: fell off a grind...), for a bail log.
    pub fn take_wipeout_checks(&mut self) -> u64 {
        std::mem::take(&mut self.skater.wipeout.state.seen)
    }
    /// Render/audio observation of the authored push, never a button timer.
    pub fn push_state(&self) -> (bool, Option<usize>, f32, bool) {
        use skate_core::player::state::PhysicalStateId;
        let grounded = self.skater.player_state.current() == PhysicalStateId::PhysicsGround;
        let flags = self.skater.animation_input.fields.flags2468;
        let active = grounded && (flags & (1 << 27) != 0 ||
            self.skater.animation.motion.animation.current_name.as_deref().is_some_and(|n| n.contains("PUSH")));
        let foot = (grounded && flags & (1 << 27) != 0 && flags & (1 << 25) != 0)
            .then_some(usize::from(flags & (1 << 26) != 0));
        let preparing = grounded && self.skater.animation.motion.animation.current_name.as_deref()
            .is_some_and(|n| n.contains("ANTIC") && !n.contains("HIPPY"));
        (active, foot, self.skater.animation_input.contacts.push_speed, preparing)
    }

    /// SanAnskateas addition: see `Feedback`.
    pub fn feedback(&self) -> Feedback {
        let deck = &self.physics.board.bodies()[skate_core::physics::board::BodyId::Deck.index()].rates;
        let ground = &self.physics.riding.ground;
        let rider = self.skater.skeleton.bodies().first().map_or(skate_core::math::Vector3::ZERO, |b| b.rates.linear_velocity);
        let v = |a: skate_core::math::Vector3| [a.x, a.y, a.z];
        let landing = &self.skater.landing_quality;
        // Type 0 lands straight (Skate's scoring calls it clean), 3 a little
        // off; 1 and 2 land sideways or spinning, and a big correction
        // (spin over half its scale) is a sketchy landing.
        let landing_grade = match (landing.landing_data_167, landing.landing_type_96) {
            (false, _) => 0,
            (true, 0) => 1,
            (true, 1 | 2) if landing.spin_92.abs() > 0.5 => 3,
            _ => 2,
        };
        Feedback {
            state: self.skater.player_state.current() as u32,
            wheels: u32::from(ground.wheel_contact_count),
            closing_speed: ground.maximum_closing_speed,
            board_velocity: v(deck.linear_velocity),
            board_spin: v(deck.angular_velocity),
            rider_velocity: v(rider),
            landing_grade,
            brake: self.skater.animation_input.fields.brake,
        }
    }
    /// SanAnskateas addition: the score HUD's view (Skate 3's ScoreModule).
    pub fn score(&self) -> ScoreView {
        self.skater.scoring.view()
    }
    /// SanAnskateas addition: see `MarkerView`.
    pub fn marker(&self) -> MarkerView {
        let (visible, can_place, can_return, progress) = self.markers.view();
        MarkerView { visible, can_place, can_return, progress }
    }
}

/// Collision for `Session::install_collision`, built off the simulation.
pub struct PreparedCollision {
    world: skate_core::physics::board_world::BoardWorld,
    grind: std::sync::Arc<crate::grind_world::StaticProvider>,
}

#[derive(Clone, Copy)]
pub struct CollisionBuilder {
    material: skate_core::physics::contact::RetailContactMaterial,
}

/// SanAnskateas addition: a collision triangle straight from Skate 3's own
/// ClusteredMesh data (the object dropper's objects): its packed surface id
/// is kept as it is, and its edge codes too unless `edges` is None (then
/// they're worked out from the triangles around it, like the host's).
#[derive(Clone, Copy)]
pub struct NativeTriangle {
    pub points: [[f32; 3]; 3],
    pub edges: Option<[u8; 3]>,
    pub surface: u16,
}

impl CollisionBuilder {
    pub fn build(
        &self,
        triangles: Vec<[[f32; 3]; 3]>,
        rails: Vec<Vec<[f32; 3]>>,
    ) -> Result<PreparedCollision, String> {
        self.build_with_native(triangles, rails, Vec::new())
    }

    /// SanAnskateas addition: `build` plus native triangles.
    pub fn build_with_native(
        &self,
        triangles: Vec<[[f32; 3]; 3]>,
        rails: Vec<Vec<[f32; 3]>>,
        native: Vec<NativeTriangle>,
    ) -> Result<PreparedCollision, String> {
        let mut map = collision_map(triangles, rails, [0.; 3], 0.);
        add_native(&mut map, native);
        Ok(PreparedCollision {
            world: crate::skate_world::collision_world(&map, self.material)?,
            grind: std::sync::Arc::new(crate::grind_world::StaticProvider::new(Some(&map))?),
        })
    }
}

/// SanAnskateas addition: native triangles join the map with their own edge
/// data. collision_world packs a triangle's surface from its material
/// (audio | physics << 7 | pattern << 12), so each retail surface id gets a
/// material that packs back to it.
fn add_native(map: &mut SkateMap, native: Vec<NativeTriangle>) {
    let mut materials = std::collections::HashMap::<u16, u32>::new();
    for t in native {
        let material = *materials.entry(t.surface).or_insert_with(|| {
            map.materials.push(material(
                format!("retail surface {}", t.surface),
                u32::from(t.surface & 0x7f),
                u32::from((t.surface >> 7) & 0x1f),
                u32::from(t.surface >> 12),
            ));
            map.materials.len() as u32
        });
        map.geometry.collision.push(Collision {
            points: t.points,
            surface: u32::from(t.surface),
            material,
            native_edges: t.edges,
        });
    }
}

/// The collision map's material (only its packed surface parts differ).
fn material(name: String, audio: u32, physics: u32, pattern: u32) -> skate_data::skate_map::Material {
    skate_data::skate_map::Material {
        name,
        flags: 0,
        friction: 0.8,
        restitution: 0.,
        color: [1.; 3],
        roughness: 1.,
        emissive: 0.,
        textures: [0; 5],
        indirect_strength: 1.,
        alpha_mode: 0,
        alpha_cutoff: 0.5,
        audio,
        physics,
        pattern,
        depth_layer: None,
        retail_definition: None,
    }
}

/// IW4L's collision as a Skate map: one material, the triangles and rails.
fn collision_map(
    triangles: Vec<[[f32; 3]; 3]>,
    rails: Vec<Vec<[f32; 3]>>,
    spawn: [f32; 3],
    heading: f32,
) -> SkateMap {
    SkateMap {
            version: 14,
            name: "IW4L collision".into(),
            spawn,
            heading,
            environment: vec![],
            materials: vec![material("MW2".into(), 0, 0, 0)],
            textures: vec![],
            geometry: Geometry {
                vertices: vec![],
                indices: vec![],
                collision: triangles
                    .into_iter()
                    .map(|points| Collision {
                        points,
                        surface: 0,
                        material: 1,
                        native_edges: None,
                    })
                    .collect(),
            },
            rails: rails
                .into_iter()
                .enumerate()
                .map(|(i, p)| Rail {
                    name: format!("iw4_edge_{i}"),
                    closed: false,
                    points: p,
                    native: None,
                })
                .collect(),
            doors: vec![],
            lights: vec![],
            routes: vec![],
            extensions: vec![],
    }
}

/// The source engine's raw XInput transport. No Bevy deadzones, button remaps,
/// trigger reconstruction or rounding are inserted ahead of its native Pad.
#[derive(Default)]
pub struct ControllerTransport {
    capabilities: [crate::input::platform::CapabilityCache; 4],
}
pub struct InputFrame {
    samples: [Result<crate::input::platform::DevicePacket, crate::input::platform::DeviceError>; 4],
}
impl ControllerTransport {
    pub fn poll(&mut self) -> InputFrame {
        InputFrame {
            samples: std::array::from_fn(|i| {
                crate::input::platform::poll_cached(i, &mut self.capabilities[i])
            }),
        }
    }
}
impl InputFrame {
    pub fn neutralize(&mut self) {
        for packet in self.samples.iter_mut().filter_map(|sample| sample.as_mut().ok()) {
            packet.state = skate_core::input::xbox::XboxState {
                buttons: 0,
                triggers: [0; 2],
                left: [0; 2],
                right: [0; 2],
            };
        }
    }
    pub fn neutral() -> Self {
        Self {
            samples: std::array::from_fn(|_|Err(crate::input::platform::DeviceError::Disconnected)),
        }
    }
    pub fn controller(&self) -> Option<usize> {
        self.samples.iter().position(Result::is_ok)
    }
    /// SanAnskateas addition: the host is aiming a gun (RB held; LB fires,
    /// the right stick aims). Skate doesn't see RB, LB or the right stick;
    /// RT stands in for RB (the plant) and gives up its own grab (the gun
    /// hand). The packet number changes with the filter, so Skate takes the
    /// new state even when nothing was pressed in between.
    pub fn aim_filter(&mut self) {
        const LB: u16 = 0x0100;
        const RB: u16 = 0x0200;
        for sample in self.samples.iter_mut() {
            if let Ok(packet) = sample {
                let state = &mut packet.state;
                let plant = state.triggers[1] > 30; // XINPUT_GAMEPAD_TRIGGER_THRESHOLD
                state.buttons &= !(LB | RB);
                if plant {
                    state.buttons |= RB;
                }
                state.triggers[1] = 0;
                state.right = [0, 0];
                packet.number ^= 0x8000_0000;
            }
        }
    }
    /// SanAnskateas addition: skitching. The left stick's x is `x` (-1..1:
    /// the tow steers the board along the vehicle; the player's stick moves
    /// him along its bumper instead), its y is dropped (up grabs the car), and
    /// so are RB (no plant), A and B (they let go: no push or brake). The
    /// packet number follows the new value, so Skate takes it even when the
    /// pad itself didn't change.
    pub fn skitch_filter(&mut self, x: f32) {
        const RB: u16 = 0x0200;
        const A: u16 = 0x1000;
        const B: u16 = 0x2000;
        let x = (x.clamp(-1.0, 1.0) * 32767.0) as i16;
        for sample in self.samples.iter_mut() {
            if let Ok(packet) = sample {
                packet.state.buttons &= !(RB | A | B);
                packet.state.left[0] = x;
                packet.state.left[1] = 0;
                packet.number = packet.number.wrapping_mul(31).wrapping_add(u32::from(x as u16)) | 0x4000_0000;
            }
        }
    }
    pub fn buttons(&self) -> u16 {
        self.samples
            .iter()
            .find_map(|s| s.as_ref().ok().map(|s| s.state.buttons))
            .unwrap_or(0)
    }
}
