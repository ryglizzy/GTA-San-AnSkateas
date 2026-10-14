//! SanAnskateas addition: replays (user 2026-10-12: Skate 3's replay editor,
//! "Take ideas and information from the .xex of Skate for the replay camera";
//! 30 s). Every camera subject publication of the last `capacity` ticks is
//! kept with the gameplay camera's frame, and `cameras` runs a fresh camera
//! over them with one of Skate 3's replay camera graphs
//! (replay01..04_cameragraph: WipeOut, LowOllie, an air shot, and the ground
//! shots ReplayLeft / ReplayTop / ReplayRight / ReplayReverse), so a replay
//! is filmed by Skate's own replay shots.
use std::collections::VecDeque;
use skate_core::camera::{CameraFrame, MovingObstacleProvider, PathObstacle};
use super::{CameraRuntime, subject::CameraSubjectSnapshot};

pub(crate) struct ReplayRecording {
    entries: VecDeque<(CameraSubjectSnapshot, Option<CameraFrame>)>,
    capacity: usize,
}

/// One recorded tick's camera, in Skate space.
#[derive(Clone, Copy, Debug)]
pub struct ReplayCamera {
    pub tick: u64,
    pub position: [f32; 3],
    /// Columns: x, y (up), z (the way it looks).
    pub basis: [[f32; 3]; 3],
    pub fov_degrees: f32,
}

impl ReplayRecording {
    pub fn new(capacity: usize) -> Self {
        Self { entries: VecDeque::with_capacity(capacity), capacity }
    }
    /// The tick the camera just published (after its advance); a tick not
    /// after the last one (a restarted engine) starts the recording again.
    pub fn record(&mut self, camera: &CameraRuntime) {
        let Some(subject) = camera.latest_subject else { return };
        if let Some((last, _)) = self.entries.back() {
            if subject.tick == last.tick {
                return;
            }
            if subject.tick < last.tick {
                self.entries.clear();
            }
        }
        if self.entries.len() == self.capacity {
            self.entries.pop_front();
        }
        self.entries.push_back((subject, camera.frame));
    }
    pub fn clear(&mut self) {
        self.entries.clear();
    }
    /// First recorded tick and how many there are.
    pub fn span(&self) -> (u64, usize) {
        (self.entries.front().map_or(0, |(s, _)| s.tick), self.entries.len())
    }
    /// The gameplay camera as it was each tick (missing frames: the next one's).
    pub fn game_cameras(&self) -> Vec<ReplayCamera> {
        let mut out: Vec<ReplayCamera> = self.entries.iter().filter_map(|(s, f)| f.map(|f| camera(s.tick, &f))).collect();
        out.dedup_by_key(|c| c.tick);
        out
    }
    /// A fresh camera running `graph` over the recording, one frame per tick.
    pub fn cameras(&self, mut runtime: CameraRuntime, dt: f32, world: &skate_core::physics::board_world::BoardWorld,
        gravity: [f32; 4], environment: &super::CameraGraphEnvironment) -> Result<Vec<ReplayCamera>, String> {
        let mut out = Vec::with_capacity(self.entries.len());
        for (i, (subject, _)) in self.entries.iter().enumerate() {
            let mut subject = *subject;
            if i == 0 {
                subject.subject.reset = 1; // starts in place (a fresh camera sat at the world's origin and swooped in from 63 m)
            }
            let frame = runtime.advance(dt, subject, world, gravity, environment, &mut NoObstacles)?;
            out.push(camera(subject.tick, &frame));
        }
        Ok(out)
    }
}

fn camera(tick: u64, f: &CameraFrame) -> ReplayCamera {
    let c = f.basis.columns;
    ReplayCamera {
        tick,
        position: [f.position[0], f.position[1], f.position[2]],
        basis: [[c[0][0], c[0][1], c[0][2]], [c[1][0], c[1][1], c[1][2]], [c[2][0], c[2][1], c[2][2]]],
        fov_degrees: f.field_of_view_degrees,
    }
}

/// No other actors (as the gameplay camera's world).
struct NoObstacles;
impl MovingObstacleProvider for NoObstacles {
    fn collect(&mut self, _: [f32; 4], _: [f32; 4], _: f32, _: &mut [PathObstacle; 50]) -> usize {
        0
    }
}
