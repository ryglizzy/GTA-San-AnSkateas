//! Original CharacterGesture82BAA320, instance82BAADD0 and helpers
//!82BAAFB0/82BAB080/82BAB258/82BAAED8. Allocation and channel names are owned
//! here; the original entry/cycle/exit decisions and channel timing are kept.
use super::motion_animation::MotionAnimation;
use skate_core::animation::{
    channel_playback::ChannelSettings,
    playback::TransitionSettings,
    playback_parameters::{AttributeSink, SettableAttribute},
    skeleton_input::name::encode,
};
use skate_core::graph::intents::IntentMap;

const CHANNELS: [&str; 3] = ["GestureBoth", "GestureRight", "GestureLeft"];
const TENTH: f32 = f32::from_bits(0x3DCC_CCCD);

pub struct CharacterGestureInputs<'a> {
    /// Actor20 resolves IMotionGraph (8258F180); virtual16 returns this map.
    pub motion_intents: &'a IntentMap,
    /// Specific MotionGraph+C58/C5C. Nonzero counts make a hand busy.
    pub busy_hands: [u32; 2],
    pub filtered_state: u32,
    pub ground321: bool,
    pub board_held311: bool,
    pub state_offboard75: bool,
    /// PhysOutAnimation+72, used only while a gesture is active.
    pub distance_to_cog: f32,
    /// ISkaterAnim virtual56: Up, Down, Left, Right gesture catalog indices.
    pub selections: Option<[u32; 4]>,
    /// ISkaterAnim virtual120, evaluated by82B988B8.
    pub suppress_up: bool,
    /// Actor+44 virtual24. When true ForceBrake does not suppress a start.
    pub force_brake_bypass: bool,
}

#[derive(Clone, Copy, Debug)]
pub struct GesturePublication {
    ///8258FB30 writes specific MotionGraph+CE4 and sets byteCE8 to1.
    pub gesture: u32,
    ///8258FB38 writes byteCE9 from direction==Down.
    pub down: bool,
}

pub struct CharacterGesture {
    active: bool,
    stage: i32,
    direction: i32,
    hands: i32,
    gesture: u32,
}
impl Default for CharacterGesture {
    fn default() -> Self {
        Self::new()
    }
}
impl CharacterGesture {
    /// Read-only diagnostics; lifecycle decisions remain in update/end.
    pub(crate) fn phase(&self) -> Option<[i32; 3]> {
        self.active.then_some([self.stage, self.hands, self.direction])
    }

    ///82BAAE70/7C/88/8C: no channel is owned until a real gesture starts.
    pub fn new() -> Self {
        Self {
            active: false,
            stage: -1,
            direction: -1,
            hands: -1,
            gesture: 0,
        }
    }

    /// EndGesture82BAA320's explicit teardown path. The native operation ends
    /// all gesture-owned channels in reverse owner order and clears the
    /// persistent selection state.
    pub fn end(&mut self, animation: &mut MotionAnimation) {
        end_all(animation);
        self.clear_active();
        self.stage = -1;
    }

    pub fn update(
        &mut self,
        animation: &mut MotionAnimation,
        input: CharacterGestureInputs<'_>,
    ) -> Result<Option<GesturePublication>, String> {
        let any_channel = CHANNELS.iter().any(|name| animation.channels.has(name));
        if self.active && !any_channel {
            self.stage = -1;
            self.clear_active();
        } else if !self.active && any_channel {
            end_all(animation);
            self.clear_active();
        }
        let held = [
            "GestureLeftHeld",
            "GestureRightHeld",
            "GestureUpHeld",
            "GestureDownHeld",
        ]
        .map(|name| has(input.motion_intents, name));
        let mut selected = select_start(input.motion_intents);
        let hands = select_hands(animation, &input);
        if selected == -1 && self.direction != -1 && !held[self.direction as usize] {
            selected = [3, 0, 2, 1]
                .into_iter()
                .find(|&direction| held[direction as usize])
                .unwrap_or(-1);
        }
        let braking = has(input.motion_intents, "ForceBrake") && !input.force_brake_bypass;
        let start = selected != -1
            && hands != -1
            && !braking
            && (!input.suppress_up || selected != 2)
            && (self.direction == -1 || !held[self.direction as usize])
            && (!self.active || selected != self.direction);
        if start {
            self.gesture = selection(selected, input.selections)?;
            let name = animation_name(self.gesture, hands, 0)?;
            self.direction = selected;
            self.stage = 0;
            let transition = TransitionSettings {
                kind: 2,
                seconds: f32::from_bits(0x3E4C_CCCD),
                under: 0,
                matching: 0,
                use_channels_from_weights: false,
            };
            animation.transition_channel(
                CHANNELS[hands as usize],
                &name,
                settings(false, true),
                transition,
                true,
                true,
            )?;
            //82BAA954..AA4C ends the other two channels, in source order.
            match hands {
                0 => {
                    animation.channels.end(CHANNELS[2]);
                    animation.channels.end(CHANNELS[1]);
                }
                1 => {
                    animation.channels.end(CHANNELS[2]);
                    animation.channels.end(CHANNELS[0]);
                }
                2 => {
                    animation.channels.end(CHANNELS[0]);
                    animation.channels.end(CHANNELS[1]);
                }
                _ => unreachable!(),
            }
            self.hands = hands;
            self.active = true;
        } else if self.active {
            if self.hands != hands {
                end_all(animation);
                //The native context-change branch preserves stage12.
                self.clear_active();
            } else {
                let channel = CHANNELS[self.hands as usize];
                if !animation.channels.in_transition(channel)
                    && animation.channels.remaining(channel) < TENTH
                {
                    match self.stage {
                        0 => self.next_stage(animation, 1)?,
                        1 if !held[self.direction as usize] => {
                            self.next_stage(animation, 2)?
                        }
                        2 => {
                            self.stage = -1;
                            self.clear_active();
                        }
                        _ => {}
                    }
                }
            }
        }
        if !self.active {
            return Ok(None);
        }
        animation.set_attribute(SettableAttribute {
            name: encode(b"GstrDistToCog"),
            value: if input.state_offboard75 {
                1.0
            } else {
                input.distance_to_cog
            },
            normalized: false,
            sequence_id: -1,
        });
        Ok(Some(GesturePublication {
            gesture: self.gesture,
            down: self.direction == 3,
        }))
    }

    fn next_stage(
        &mut self,
        animation: &mut MotionAnimation,
        stage: i32,
    ) -> Result<(), String> {
        let name = animation_name(self.gesture, self.hands, stage)?;
        self.stage = stage;
        //82BAAED8 -> channel virtual20=82D1D030 chooses embedded Sequence,
        //vtable8231E1F8. It waits for the old clip's actual end; it is not a
        //zero-duration blend. The helper enables resurrection and creation.
        let transition = TransitionSettings {
            kind: 4,
            seconds: 0.0,
            under: 0,
            matching: 0,
            use_channels_from_weights: false,
        };
        animation.transition_channel(
            CHANNELS[self.hands as usize],
            &name,
            settings(stage == 1, false),
            transition,
            true,
            true,
        )?;
        Ok(())
    }
    fn clear_active(&mut self) {
        self.active = false;
        self.direction = -1;
        self.hands = -1;
    }
}

fn settings(keep_alive: bool, hold_in: bool) -> ChannelSettings {
    ChannelSettings {
        priority: 0,
        keep_alive,
        mirrored: false,
        speed: 1.0,
        blend_in: TENTH,
        hold_during_blend_in: hold_in,
        blend_out: TENTH,
        hold_during_blend_out: true,
        use_attributes: false,
    }
}
fn end_all(animation: &mut MotionAnimation) {
    for index in [2, 1, 0] {
        animation.channels.end(CHANNELS[index]);
    }
}
fn has(intents: &IntentMap, name: &str) -> bool {
    intents.contains_key(name)
}
fn select_start(intents: &IntentMap) -> i32 {
    [
        (3, "GestureDownStart"),
        (0, "GestureLeftStart"),
        (2, "GestureUpStart"),
        (1, "GestureRightStart"),
    ]
    .into_iter()
    .find(|(_, name)| has(intents, name))
    .map_or(-1, |(direction, _)| direction)
}
///82BAB258: suppress occupied special channels/mount actions, then choose
///the actual available hand. Offboard states6/7 have a separate board rule.
fn select_hands(animation: &MotionAnimation, input: &CharacterGestureInputs<'_>) -> i32 {
    if ["RetrieveBoard", "Shove", "WipeoutPushOff"]
        .iter()
        .any(|name| animation.channels.has(name))
        || has(input.motion_intents, "OB_Mount")
        || has(input.motion_intents, "OB_Dismount")
    {
        return -1;
    }
    if matches!(input.filtered_state, 6 | 7) && !input.ground321 {
        return if input.board_held311 { 2 } else { 0 };
    }
    match (input.busy_hands[0] != 0, input.busy_hands[1] != 0) {
        (false, false) => 0,
        (false, true) => 1,
        (true, false) => 2,
        (true, true) => -1,
    }
}
fn selection(direction: i32, selections: Option<[u32; 4]>) -> Result<u32, String> {
    let index = match direction {
        0 => 2,
        1 => 3,
        2 => 0,
        3 => 1,
        _ => return Ok(37),
    };
    Ok(selections.ok_or("CharacterGesture needs the actual skater gesture selections")?[index])
}
fn animation_name(id: u32, hands: i32, stage: i32) -> Result<String, String> {
    let prefix = NAMES
        .get(id as usize)
        .ok_or_else(|| format!("Invalid stock gesture selection {id}"))?;
    Ok(format!(
        "{prefix}_{}_{}",
        ["BOTH", "RIGHT", "LEFT"][hands as usize],
        ["INTO", "CYC", "OUT"][stage as usize]
    ))
}
//82F881D0..83C4 constructs this exact37-entry table at830BF5D8.
const NAMES: [&str; 37] = [
    "B_GSTR_AIRGUITAR",
    "B_GSTR_AIRPLANE",
    "B_GSTR_BOXING",
    "B_GSTR_BRUCE_LEE",
    "B_GSTR_CHECKTIME",
    "B_GSTR_DEVIL",
    "B_GSTR_DBLE_GUN",
    "B_GSTR_DUNNO",
    "B_GSTR_FINGERWAG",
    "B_GSTR_FISTS",
    "B_GSTR_BICEPFLEX",
    "B_GSTR_FLIPTABLE",
    "B_GSTR_FONZ_EH",
    "B_GSTR_FREEDOM",
    "B_GSTR_FU_FIST",
    "B_GSTR_GETAWAY",
    "B_GSTR_GETOUTTAHERE",
    "B_GSTR_HANDCUFFS",
    "B_GSTR_HIGHPUMP",
    "B_GSTR_LOWPUMP",
    "B_GSTR_PREWIND",
    "B_GSTR_PEACE",
    "B_GSTR_POINT",
    "B_GSTR_RAISEROOF",
    "B_GSTR_SHAKA",
    "B_GSTR_SHRUG",
    "B_GSTR_POINT_SKY",
    "B_GSTR_SNAP",
    "B_GSTR_SOULARCH",
    "B_GSTR_SPOCK",
    "B_GSTR_SURFSUP",
    "B_GSTR_SWINGHIGH",
    "B_GSTR_SWINGLOW",
    "B_GSTR_THROWARMS",
    "B_GSTR_THMB_DWN",
    "B_GSTR_WINGS",
    "B_GSTR_YARDSALE",
];

#[cfg(feature = "character-gesture-self-test")]
mod stock_verification {
    use super::*;

    pub(super) fn verify(root: &std::path::Path) {
        let banks = skate_data::animation_banks::AnimationBanks::load(root).unwrap();
        let evaluator = crate::animation_pose::PoseEvaluator::from_banks(&banks).unwrap();
        let mut animation = MotionAnimation::from_metadata(banks.metadata().unwrap());
        animation.set_hierarchy(&evaluator.frames.bone_names, &evaluator.frames.mirror_indices).unwrap();
        let mut intents = IntentMap::new();
        let mut completed = 0;
        // Isolated graph fixtures exercise all authored hand clips. These
        // fixtures do not claim that every hand is free in live gameplay.
        for mirrored in [false, true] {
        for (hands, busy) in [(0, [0, 0]), (1, [0, 1]), (2, [1, 0])] {
            for id in 0..37 {
                animation.reset_from_stock();
                animation.skater_animation_flags = Some(if mirrored { 0x4000_0000 } else { 0 });
                let mut gesture = CharacterGesture::new();
                let mut phases = 0;
                let mut ended = false;
                for tick in 0..360 {
                    intents.clear();
                    if tick == 0 { intents.insert("GestureUpStart", 1.0); }
                    if tick < 90 { intents.insert("GestureUpHeld", 1.0); }
                    let publication = gesture.update(&mut animation, CharacterGestureInputs {
                        motion_intents: &intents, busy_hands: busy, filtered_state: 1,
                        ground321: true, board_held311: false, state_offboard75: false,
                        distance_to_cog: 1.0, selections: Some([id; 4]),
                        suppress_up: false, force_brake_bypass: false,
                    }).unwrap_or_else(|error| panic!("id={id} hands={hands}: {error}"));
                    if let Some(p) = publication {
                        assert_eq!(p.gesture, id);
                        let [stage, actual_hands, _] = gesture.phase().unwrap();
                        assert_eq!(actual_hands, hands);
                        phases |= 1 << stage;
                    } else if tick > 90 && phases != 0 { ended = true; break; }
                    animation.apply_parameters().unwrap();
                    animation.advance(1.0 / 60.0, 0.0);
                }
                assert!(ended && phases == 7, "id={id} hands={hands}: phases={phases} ended={ended}");
                completed += 1;
            }
        }
        }
        for (busy, category, ground, board, expected) in [
            ([0, 0], 1, true, false, 0), ([0, 1], 1, true, false, 1),
            ([1, 0], 1, true, false, 2), ([1, 1], 1, true, false, -1),
            ([0, 0], 6, false, true, 2), ([0, 0], 7, false, false, 0),
        ] {
            animation.reset_from_stock(); intents.clear();
            let input = CharacterGestureInputs { motion_intents: &intents, busy_hands: busy,
                filtered_state: category, ground321: ground, board_held311: board,
                state_offboard75: category == 6 || category == 7, distance_to_cog: 1.0,
                selections: Some([0; 4]), suppress_up: false, force_brake_bypass: false };
            assert_eq!(select_hands(&animation, &input), expected);
        }
        for action in ["OB_Mount", "OB_Dismount"] {
            intents.clear(); intents.insert(action, 1.0);
            let input = CharacterGestureInputs { motion_intents: &intents, busy_hands: [0, 0],
                filtered_state: 6, ground321: false, board_held311: true, state_offboard75: true,
                distance_to_cog: 1.0, selections: Some([0; 4]), suppress_up: false, force_brake_bypass: false };
            assert_eq!(select_hands(&animation, &input), -1);
        }
        println!("PASS: {completed}/222 authored BOTH/RIGHT/LEFT entry-cycle-exit variants across both mirror flags and native hand/mount restrictions");
    }
}

#[cfg(feature = "character-gesture-self-test")]
pub(crate) fn verify_stock_hand_variants(root: &std::path::Path) {
    stock_verification::verify(root);
}
