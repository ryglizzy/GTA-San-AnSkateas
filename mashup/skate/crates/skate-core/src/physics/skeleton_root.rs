//! Skeleton::UpdateRootTransforms82BE0318: actual board prediction and the
//! retained animation-to-board/world frames. Full Reckoning is an input owner.
use super::{
    board_ground::angle_between,
    board_motion_output::inverse_length_squared,
    native_arithmetic::dot3,
    skeleton_animation_record::{AnimationPartTransform, IDENTITY, compose_affine},
};
use crate::{math::Vector3, trigonometry};
use std::sync::atomic::{AtomicU32, Ordering};

#[derive(Clone, Debug)]
pub struct SkeletonRootFrames {
    pub board: AnimationPartTransform,
    pub inverse_board: AnimationPartTransform,
    pub previous_board_position: [f32; 4],
    pub predicted_board_position: [f32; 4],
    pub supplied_prediction: Option<[f32; 4]>,
    pub animation_to_board: AnimationPartTransform,
    pub animation_to_world: AnimationPartTransform,
    pub world_to_animation: AnimationPartTransform,
    pub heading_alignment: AnimationPartTransform,
    pub initialize_heading: bool,
}
impl Default for SkeletonRootFrames {
    fn default() -> Self {
        // Skeleton ctor82BD7260 matrix seeds,16416=0 and16417=1.
        Self {
            board: IDENTITY,
            inverse_board: IDENTITY,
            previous_board_position: [0.0; 4],
            predicted_board_position: [0.0; 4],
            supplied_prediction: None,
            animation_to_board: IDENTITY,
            animation_to_world: IDENTITY,
            world_to_animation: IDENTITY,
            heading_alignment: IDENTITY,
            initialize_heading: true,
        }
    }
}
impl SkeletonRootFrames {
    ///82BDFE58: teleport prediction uses the current physical deck position;
    ///the heading and remaining root composition match82BE0318.
    pub fn update_teleport(
        &mut self,
        board: AnimationPartTransform,
        animation_board: &AnimationPartTransform,
        reckoning_frame_816: &AnimationPartTransform,
    ) {
        self.initialize_heading = true;
        self.supplied_prediction = Some(board[3]);
        self.update(board, [0.0; 4], 0.0, animation_board, reckoning_frame_816);
        //82BDFF0C differs from ordinary update's previous-position snapshot.
        self.previous_board_position = board[3];
    }

    /// Reset82BD9990 writes these two frames from the initial mapped pose.
    /// Other root histories retain their independently initialized state.
    pub fn reset_initial_alignment(&mut self, animation_to_world: AnimationPartTransform) {
        self.animation_to_world = animation_to_world;
        self.world_to_animation = inverse_rigid(&animation_to_world);
    }

    pub fn update(
        &mut self,
        board: AnimationPartTransform,
        board_velocity: [f32; 4],
        time_step: f32,
        animation_board: &AnimationPartTransform,
        reckoning: &AnimationPartTransform,
    ) {
        let kept = (self.animation_to_board, self.animation_to_world, self.board[3]); // SanAnskateas addition (the guard below)
        self.previous_board_position = self.board[3];
        self.board = board;
        self.inverse_board = inverse_rigid(&board);
        self.predicted_board_position = self.supplied_prediction.take().unwrap_or_else(|| {
            std::array::from_fn(|i| board_velocity[i].mul_add(time_step, board[3][i]))
        });
        let heading_retaken = self.initialize_heading; // SanAnskateas addition (the guard's note)
        if self.initialize_heading {
            //8296EC98 uses one rsqrt refinement, angle in[0,2pi], not atan2.
            let at = Vector3::new(animation_board[2][0], 0.0, animation_board[2][2]);
            let forward = Vector3::new(0.0, 0.0, 1.0);
            let mut angle = angle_between(at, forward);
            // Normalize before the sign test, exactly as the angle helper.
            let at4 = [at.x, at.y, at.z, 0.0];
            let sq = dot3(at4, at4);
            if sq > f32::from_bits(0x38D1_B717) {
                let inverse = inverse_length_squared(sq, 1);
                let x = at.x * inverse;
                // dot(cross(normalized_at, forward), world_up) == -x.
                if 0.0 > -x {
                    angle = f32::from_bits(0x40C9_0FDB) - angle;
                }
            }
            let (sin, cos) = trigonometry::sin_cos(angle);
            self.heading_alignment = [
                [cos, 0.0, -sin, 0.0],
                [0.0, 1.0, 0.0, 0.0],
                [sin, 0.0, cos, 0.0],
                [0.0; 4],
            ];
            self.initialize_heading = false;
        }
        let mut remove_board_translation = IDENTITY;
        remove_board_translation[3] = animation_board[3].map(|v| -v);
        let local = compose_affine(&self.heading_alignment, &remove_board_translation);
        self.animation_to_board = compose_affine(reckoning, &local);
        let mut world_translation = IDENTITY;
        world_translation[3] = self.predicted_board_position;
        self.animation_to_world =
            orthonormalize(compose_affine(&world_translation, &self.animation_to_board));
        self.world_to_animation = inverse_rigid(&self.animation_to_world);
        // SanAnskateas addition: the KnownAir guard (skeleton_air_frames.rs)
        // for the ground/physics path. Two engine stops (2026-10-09, once
        // right after a session-marker reset, once dropping off a bench's
        // edge) had this frame NaN, then the COM frames and torque. Keep the
        // last good frame, moved with the board, and note which input was bad.
        if is_finite_frame(&self.animation_to_world)
            && is_finite_frame(&self.world_to_animation)
            && is_finite_frame(&self.animation_to_board)
        {
            GROUND_TRIPS.store(0, Ordering::Relaxed);
            return;
        }
        note_trip(&GROUND_TRIPS, || {
            format!(
                "skeleton root NaN caught (ground update): board {}, animation board {}, reckoning {}, heading {}{}, predicted position {}",
                frame_state(&board),
                frame_state(animation_board),
                frame_state(reckoning),
                frame_state(&self.heading_alignment),
                if heading_retaken { " (just taken)" } else { "" },
                vector_state(self.predicted_board_position),
            )
        });
        self.animation_to_board = if is_finite_frame(&kept.0) { kept.0 } else { IDENTITY };
        let mut keep = kept.1;
        let moved: [f32; 4] = std::array::from_fn(|i| board[3][i] - kept.2[i]);
        if is_finite_frame(&keep) && moved.iter().all(|v| v.is_finite()) {
            for i in 0..3 {
                keep[3][i] += moved[i];
            }
        } else {
            keep = IDENTITY;
            keep[3] = self.predicted_board_position;
        }
        if !is_finite_frame(&self.heading_alignment) {
            self.heading_alignment = IDENTITY;
            self.initialize_heading = true;
        }
        self.animation_to_world = keep;
        self.world_to_animation = inverse_rigid(&keep);
    }
}

/// SanAnskateas addition: consecutive NaN frames each guard caught; a note
/// goes to the host's log on the first one and every 120th after it.
pub(crate) static GROUND_TRIPS: AtomicU32 = AtomicU32::new(0);
pub(crate) static AIR_TRIPS: AtomicU32 = AtomicU32::new(0);
pub(crate) static PLANT_TRIPS: AtomicU32 = AtomicU32::new(0);

pub(crate) fn note_trip(trips: &AtomicU32, text: impl FnOnce() -> String) {
    let n = trips.fetch_add(1, Ordering::Relaxed);
    if n % 120 == 0 {
        let mut text = text();
        if n > 0 {
            text += &format!(" (still, {} frames in a row)", n + 1);
        }
        crate::notes::note(text);
    }
}

pub(crate) fn is_finite_frame(m: &AnimationPartTransform) -> bool {
    m.iter().flatten().all(|v| v.is_finite())
}

/// "ok", "NaN" or "degenerate (axes ...)" for a note.
pub(crate) fn frame_state(m: &AnimationPartTransform) -> String {
    if !is_finite_frame(m) {
        return "NaN".into();
    }
    let length = |a: [f32; 4]| (a[0] * a[0] + a[1] * a[1] + a[2] * a[2]).sqrt();
    let axes = [length(m[0]), length(m[1]), length(m[2])];
    if axes.iter().any(|&l| l < 1e-3) {
        format!("degenerate (axes {:.3} {:.3} {:.3})", axes[0], axes[1], axes[2])
    } else {
        "ok".into()
    }
}

pub(crate) fn vector_state(v: [f32; 4]) -> String {
    if v[..3].iter().all(|x| x.is_finite()) {
        format!("{:.2} {:.2} {:.2}", v[0], v[1], v[2])
    } else {
        "NaN".into()
    }
}

///825C5710: reverse-axis Gram-Schmidt, two rsqrt refinements, translation copy.
pub(crate) fn orthonormalize(source: AnimationPartTransform) -> AnimationPartTransform {
    let mut result = source;
    for axis in (0..3).rev() {
        let mut vector = source[axis];
        for prior in ((axis + 1)..3).rev() {
            let projection = dot3(result[prior], source[axis]);
            for (lane, value) in vector.iter_mut().enumerate() {
                *value -= result[prior][lane] * projection;
            }
        }
        let reciprocal = inverse_length_squared(dot3(vector, vector), 2);
        result[axis] = vector.map(|v| v * reciprocal);
    }
    result
}

/// Inline rigid inverse: transposeXYZ, zero stored W, translation Z,Y,X FMA.
pub(crate) fn inverse_rigid(source: &AnimationPartTransform) -> AnimationPartTransform {
    let mut result = IDENTITY;
    for axis in 0..3 {
        result[axis] = [source[0][axis], source[1][axis], source[2][axis], 0.0];
    }
    let translation = source[3].map(|v| 0.0 - v);
    result[3] = std::array::from_fn(|i| {
        let z = translation[2] * result[2][i];
        let y = translation[1].mul_add(result[1][i], z);
        translation[0].mul_add(result[0][i], y)
    });
    result
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn actual_board_prediction_and_source_heading_build_the_animation_frame() {
        let mut roots = SkeletonRootFrames::default();
        let mut board = IDENTITY;
        board[3] = [10.0, 2.0, 0.0, 0.0];
        let mut animation = IDENTITY;
        animation[3] = [1.0, 2.0, 3.0, 0.0];
        roots.update(board, [5.0, 0.0, 0.0, 0.0], 0.02, &animation, &IDENTITY);
        assert!((roots.predicted_board_position[0] - 10.1).abs() < 1e-6);
        let recentered = compose_affine(&roots.animation_to_board, &animation);
        assert!(recentered[3].iter().all(|v| v.abs() < 1e-6));
        assert!(!roots.initialize_heading);
        roots.supplied_prediction = Some([30.0, 40.0, 50.0, 0.0]);
        roots.update(board, [5.0, 0.0, 0.0, 0.0], 0.02, &animation, &IDENTITY);
        assert_eq!(roots.predicted_board_position, [30.0, 40.0, 50.0, 0.0]);
        assert_eq!(roots.supplied_prediction, None);
        assert_eq!(roots.previous_board_position, board[3]);
        let product = compose_affine(&roots.world_to_animation, &roots.animation_to_world);
        for axis in 0..4 {
            for lane in 0..4 {
                assert!((product[axis][lane] - IDENTITY[axis][lane]).abs() < 1e-5);
            }
        }
    }
}
