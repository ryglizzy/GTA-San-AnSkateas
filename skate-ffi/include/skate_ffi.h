/* skate_ffi.h - C interface to the Skate 3 Rust engine (32-bit skate_ffi.dll).
 *
 * Link against skate_ffi.dll.lib and ship skate_ffi.dll beside the game.
 *
 * Threads: the engine runs on its own thread and every call waits for it.
 * Use a session from one thread at a time.
 *
 * Space: positions and directions are in the host game's world space, Z up,
 * in host units; meters_per_unit converts them to Skate's metres (1.0 for
 * GTA San Andreas, 0.0254 for MW2). Yaw is radians counter-clockwise from
 * the host's +X axis around +Z. For San Andreas, yaw = ped heading + pi/2.
 *
 * Errors: functions returning int give >= 0 on success and -1 on failure;
 * sk_last_error() then describes it (valid until the next failure on the
 * same thread).
 */
#ifndef SKATE_FFI_H
#define SKATE_FFI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SK_API
#define SK_API __declspec(dllimport)
#endif
#define SK_CALL __cdecl

typedef struct SkSession SkSession;

/* Raw Xbox 360 pad state; same layout as XInput's XINPUT_GAMEPAD. */
typedef struct SkControls {
    uint16_t buttons;
    uint8_t triggers[2];
    int16_t left[2];
    int16_t right[2];
} SkControls;

typedef struct SkPose {
    uint64_t tick;            /* engine steps since the session started */
    float root[16];           /* skater root transform, column-major 4x4 */
    float velocity[3];        /* board velocity, host units per second */
    uint32_t bone_count;      /* matrices available from sk_get_bones */
    int32_t has_camera;       /* nonzero when the camera fields are set */
    float camera_position[3];
    float camera_forward[3];  /* unit vector the Skate camera looks along */
    float camera_up[3];
    float camera_fov;         /* degrees */
} SkPose;

/* One recorded engine tick's camera for a replay (sk_replay_cameras). */
typedef struct SkReplayCamera {
    uint64_t tick;     /* the same numbering as SkPose.tick */
    float position[3];
    float forward[3];  /* unit vector it looks along */
    float up[3];
    float fov;         /* degrees */
} SkReplayCamera;

typedef struct SkWorldInfo {
    uint32_t generation; /* compare with what sk_install_world/sk_queue_world returned */
    uint32_t triangles;
    uint32_t rails;      /* grind rails found in the triangles */
    uint32_t failures;   /* background builds that failed so far */
    float build_ms;
} SkWorldInfo;

/* Native character diagnostics from the last completed engine snapshot.
 * channels: bits 0..5 = Both, Right, Left, RetrieveBoard, Shove, WipeoutPushOff.
 * flags: bits 0..6 = OB_Mount, OB_Dismount, ForceBrake, suppress_up,
 * force_brake_bypass, ground321, state_offboard75.
 * end_calls counts explicit native EndGesture/suspend teardown calls; it is
 * diagnostic and is not a count of successfully performed gestures.
 * stage: -1 inactive, 0 INTO, 1 CYC, 2 OUT. hands: -1/0 BOTH/1 RIGHT/2 LEFT.
 * direction: -1 inactive, 0 LEFT, 1 RIGHT, 2 UP, 3 DOWN. */
typedef struct SkCharacterState {
    uint32_t state, filtered_state, board_held, busy_hands[2];
    uint32_t channels, flags, end_calls;
    int32_t gesture, stage, hands, direction;
} SkCharacterState;
typedef char sk_character_state_size_check[sizeof(SkCharacterState) == 48 ? 1 : -1];
SK_API int SK_CALL sk_character_state(SkSession* session, SkCharacterState* out);

/* A host skeleton bone for sk_rig_setup. */
typedef struct SkRigBone {
    const char* skate;       /* Skate bone it follows; NULL: rides on its parent */
    const char* skate_child; /* Skate bone at the end of its segment; NULL: none */
    int32_t parent;          /* index earlier in the array, or -1 */
    int32_t child;           /* host bone at the end of its segment, or -1 */
    float bind[16];          /* bind pose in the host model's space, column-major */
} SkRigBone;

/* The skater's moment-to-moment state for skateboard sounds. The counters
 * only go up: a change since the last call means that many pops, landings,
 * grinds or bails happened in between. Velocities in host units per second,
 * host space. */
typedef struct SkFeedback {
    uint32_t state;           /* Skate's physical state: 100s riding (101 powerslide), 200s air,
                                 300 bail, 400s grinds, 500s off the board, 600s plants */
    uint32_t wheels;          /* wheels touching the ground (0-4) */
    float board_velocity[3];
    float board_spin[3];      /* the board's angular velocity, rad/s */
    float rider_velocity[3];  /* the skater's body */
    uint32_t pops, landings, grinds, bails;
    float pop_speed;          /* upward board speed of the last pop */
    float landing_speed;      /* how hard the last landing hit */
    float bail_speed;         /* the body's speed when the last bail began */
    uint32_t landing_grade;   /* the last landing as Skate 3 grades it: 0 none yet,
                                 1 clean, 2 okay, 3 sketchy */
    float brake;              /* how hard the foot brake is on, 0-1 */
    uint32_t dismounts;       /* steps off the board while riding (Y) */
    uint32_t bail_checks[2];  /* Skate's wipeout checks behind the last bail, a bit per
                                 request number (2: the board hit something at speed,
                                 0: the body did, 17: fell off a grind...) */
    uint32_t bail_first_check; /* the one that fired first; 0xFFFFFFFF: none (a car hit) */
} SkFeedback;

/* Skate 3's own trick recognition and scoring. A sequence (one air, grind
 * or manual run) is published into the line when it lands; the line timer
 * drains, and when it runs out the line is banked into the total. */
typedef struct SkScore {
    char trick[64];           /* Skate 3 text key of the last trick announced, e.g.
                                 "ID_TRICK_FLIP_KICKFLIP"; "" for none */
    uint32_t tricks;          /* counts announcements */
    uint32_t converts;        /* counts announced tricks turning into another (trick holds the new one) */
    uint32_t sequences;       /* counts sequences landed (last_reward holds the newest's points) */
    uint32_t bails;           /* counts sequences cut short by a bail */
    uint32_t banks;           /* counts lines banked into the total */
    uint32_t stance;          /* of the last announcement: 1 switch, 2 fakie */
    int32_t sequence_active;
    float sequence;           /* the running sequence's points, multiplier included */
    float line;               /* points landed in the current line */
    float total;              /* points of every sequence landed this session */
    float multiplier;
    float line_time;          /* the line timer, 1 full down to 0 */
    float last_reward;        /* points the last landed sequence earned */
    float banked;             /* points the last bank added to the total */
} SkScore;

/* The session marker menu Skate 3 shows while LB is held. */
typedef struct SkMarker {
    int32_t visible;          /* LB is held */
    int32_t can_place;        /* LB + D-pad down places a marker here */
    int32_t can_return;       /* a marker is set: hold LB + D-pad up to go back to it */
    float progress;           /* 0..1 while holding to go back */
} SkMarker;

/* One placed object dropper object (sk_objects_set). kind: its line in
 * skate-objects\objects.txt (0 = first). transform (host space, 16 floats,
 * column-major, rotation and translation only) moves the object's model,
 * taken in host axes and units, into the world: a model point (x, y, z) of
 * its .skom (Skate axes, metres) is first (x, -z, y) / meters_per_unit. */
typedef struct SkObject {
    uint32_t kind;
    float transform[16];
} SkObject;

/* Compile-time checks that this header matches the DLL. */
typedef char sk_controls_size_check[sizeof(SkControls) == 12 ? 1 : -1];
typedef char sk_pose_size_check[sizeof(SkPose) == 136 ? 1 : -1];
typedef char sk_world_info_size_check[sizeof(SkWorldInfo) == 20 ? 1 : -1];
typedef char sk_feedback_size_check[sizeof(SkFeedback) == 96 ? 1 : -1];
typedef char sk_score_size_check[sizeof(SkScore) == 120 ? 1 : -1];
typedef char sk_marker_size_check[sizeof(SkMarker) == 16 ? 1 : -1];
typedef char sk_object_size_check[sizeof(SkObject) == 68 ? 1 : -1];

/* Starts a session. assets_dir (UTF-8) is the skate-data folder converted
 * from your own Skate 3 default.xex. triangles: triangle_count * 9 floats.
 * rails: rail_count polylines; rail_lengths[i] points each, all packed in
 * rail_points (3 floats per point). Pass NULL/0 for no rails.
 * Returns NULL on failure. */
SK_API SkSession* SK_CALL sk_session_new(const char* assets_dir,
                                         const float* triangles, uint32_t triangle_count,
                                         const float* rail_points, const uint32_t* rail_lengths,
                                         uint32_t rail_count, float meters_per_unit);
/* sk_session_new uses Skate's "easy" physics; this picks the difficulty:
 * "easy", "normal" (Skate 3's default; also used for NULL) or "hardcore". */
SK_API SkSession* SK_CALL sk_session_new_mode(const char* assets_dir,
                                              const float* triangles, uint32_t triangle_count,
                                              const float* rail_points, const uint32_t* rail_lengths,
                                              uint32_t rail_count, float meters_per_unit,
                                              const char* difficulty);
SK_API void SK_CALL sk_session_free(SkSession* session);

/* Optional: decode animation banks early (e.g. on a loading thread). */
SK_API int SK_CALL sk_preload(const char* assets_dir);

/* Swap in new collision, e.g. as the world streams around the player. */
SK_API int SK_CALL sk_install_collision(SkSession* session,
                                        const float* triangles, uint32_t triangle_count,
                                        const float* rail_points, const uint32_t* rail_lengths,
                                        uint32_t rail_count);

/* The world the skater rides, from host triangles (9 floats each), with
 * grind rails found automatically. sk_install_world blocks until it is in;
 * sk_queue_world builds it in the background and the next sk_update/sk_step
 * after it finishes installs it (a newer request replaces an older one).
 * Both return the world's generation, or -1. */
SK_API int SK_CALL sk_install_world(SkSession* session, const float* triangles, uint32_t triangle_count);
SK_API int SK_CALL sk_queue_world(SkSession* session, const float* triangles, uint32_t triangle_count);
SK_API int SK_CALL sk_world_info(SkSession* session, SkWorldInfo* out);

/* The object dropper. sk_objects_load reads Setup's skate-objects folder
 * (UTF-8 path) and returns how many kinds of object there are, or -1.
 * sk_objects_set replaces the placed objects (count 0 clears them): they
 * keep Skate 3's own collision data, their rails are found, and the current
 * world is rebuilt with them in the background like sk_queue_world (every
 * later world includes them too). Returns that world's generation (0 before
 * any world was built), or -1, in which case nothing changed. */
SK_API int SK_CALL sk_objects_load(SkSession* session, const char* dir);
/* One kind's collision triangles in model space (host axes and units: what
 * SkObject.transform moves), 9 floats each, wound like sk_install_world's.
 * Writes at most max; returns how many there are (max 0 to ask), or -1. */
SK_API int SK_CALL sk_objects_triangles(SkSession* session, uint32_t kind, float* out, uint32_t max);
SK_API int SK_CALL sk_objects_set(SkSession* session, const SkObject* objects, uint32_t count);

/* Fit a host skeleton (parents before children) to the skater; facing_yaw
 * turns the host model's forward onto the skater's (pi for SA peds). Then
 * sk_rig_pose writes one world matrix per bone (16 floats, column-major)
 * for the latest pose and returns how many it wrote. */
/* Render-only: five floats: native left/right support weights, world deck normal. */
SK_API int SK_CALL sk_foot_support(SkSession* session, float* out);
/* Authored push observation. Counters accumulate per native tick; anatomical feet. */
typedef struct SkPushState {
    uint32_t active;
    int32_t contact_foot; /* -1: no ground stroke, 0: left, 1: right */
    uint32_t contacts[2];
    float speed;
} SkPushState;
typedef char sk_push_state_size_check[sizeof(SkPushState) == 20 ? 1 : -1];
SK_API int SK_CALL sk_push_state(SkSession* session, SkPushState* out);
/* Left/right visual push contact weights and time offset from SkPose.tick (in ticks). */
SK_API int SK_CALL sk_pose_contacts(SkSession* session, float out[3]);
/* Left/right trick-plant weights, then the native contact point and normal in
 * host space. A zero normal asks the host to sample the surface under the foot. */
SK_API int SK_CALL sk_ground_plant(SkSession* session, float out[8]);
/* Two records of seven floats: grip weight, deck-local point, hand-local palm.
 * Returns the deck joint index, or -1 when there is no replay grip. */
SK_API int SK_CALL sk_replay_grips(SkSession* session, float out[14]);
/* 1 during native ground anticipation (excluding hippy jump), 0 otherwise, -1 on error. */
SK_API int SK_CALL sk_preparing_pop(SkSession* session);

SK_API int SK_CALL sk_rig_setup(SkSession* session, const SkRigBone* bones, uint32_t count, float facing_yaw);
SK_API int SK_CALL sk_rig_pose(SkSession* session, float* out, uint32_t count);
/* facing_yaw = NAN measures the turn from both skeletons' body frames
 * (hips to chest, heels to toes); this returns it as x, y, z, w. */
SK_API int SK_CALL sk_rig_facing(SkSession* session, float* out);
/* Arms, each 0..1: elbow_follow is how far (times 90 degrees) an upper arm
 * may roll round itself to point its elbow like the skater's (0: never);
 * clavicle_follow 0 keeps shoulders on the chest, 1 moves them like the
 * skater's. */
SK_API int SK_CALL sk_rig_tuning(SkSession* session, float elbow_follow, float clavicle_follow);
/* Diagnostics: 6 floats per arm from the last sk_rig_pose (solved, roll
 * before and after the limit, clavicle lift, arm and bind angle from down,
 * in degrees). Returns how many floats there are. */
SK_API int SK_CALL sk_rig_debug(SkSession* session, float* out, uint32_t count);

/* The skateboard (deck, trucks, wheels), from board.json in the converted
 * data. One surface per texture. */
typedef struct SkBoardSurface {
    uint32_t first_vertex;   /* its vertices in sk_board_pose's output */
    uint32_t vertex_count;
    const uint16_t* indices; /* triangle list, relative to first_vertex */
    uint32_t index_count;
    const float* uvs;        /* u, v per vertex of this surface */
    const uint8_t* rgba;     /* its texture, width * height * 4 bytes, top row first */
    uint32_t width, height;
} SkBoardSurface;
typedef char sk_board_surface_size_check[sizeof(void*) != 4 || sizeof(SkBoardSurface) == 32 ? 1 : -1];

/* Loads the board on the first call; writes up to max surfaces to out and
 * returns how many there are. Pointers stay valid until the session is freed. */
SK_API int SK_CALL sk_board_mesh(SkSession* session, SkBoardSurface* out, uint32_t max);
/* The board as the skater holds it: 6 floats per vertex (position, normal)
 * in host world space. Returns the vertex count. */
SK_API int SK_CALL sk_board_pose(SkSession* session, float* out, uint32_t max_vertices);

/* Drop the skater onto the board at position[3], facing yaw. */
SK_API int SK_CALL sk_activate(SkSession* session, const float* position, float yaw);

/* Give the board and skater a velocity (host units per second), e.g. to
 * carry the host character's momentum onto the board. Call right after
 * sk_activate. */
SK_API int SK_CALL sk_set_velocity(SkSession* session, const float* velocity);

/* A host vehicle hit the skater: Skate's own vehicle bail (and its respawn
 * after), with velocity (host units per second) added to the body and board
 * (or board_velocity to the board, when not NULL), spinning at spin (rad/s,
 * host space; NULL: a tumble about the push; given, he tumbles freely until
 * he first touches something), starting lift host units higher (onto a
 * car's hood). */
SK_API int SK_CALL sk_knock(SkSession* session, const float* velocity, const float* spin, float lift,
                            const float* board_velocity);

/* Advance by dt seconds of game time, reading the Xbox pad itself.
 * Returns the number of fixed engine steps run (0 is normal). */
SK_API int SK_CALL sk_update(SkSession* session, float dt);

/* sk_update without waiting: takes the results of the update the last call
 * started (waiting only if it hasn't finished), starts the next one on the
 * engine thread and returns, so the host's frame and the engine's steps run
 * side by side. Pose, feedback and score are one host frame old. Returns the
 * steps the finished update ran (0 on the first call). Any other call takes
 * the update under way first. */
SK_API int SK_CALL sk_update_async(SkSession* session, float dt);

/* Run exactly one fixed step with the given pad state instead. */
SK_API int SK_CALL sk_step(SkSession* session, const SkControls* controls);

SK_API int SK_CALL sk_suspend_input(SkSession* session);

/* Pad input the host takes for itself, from the next update that reads the
 * pad. Flags: 1 = aiming a gun (Skate doesn't see RB, LB or the right stick;
 * RT works as RB, the plant). 0 gives everything back. */
SK_API int SK_CALL sk_set_input_filter(SkSession* session, unsigned int flags);

/* Native character gestures. Selections are catalog IDs (0-36) in Up, Down,
 * Left, Right order. The low four bits of held/pressed use that order.
 * A nonzero neutral flag advances animation with skating controls released. */
SK_API int SK_CALL sk_set_character_gestures(SkSession* session, const uint8_t selections[4],
                                             uint8_t held, uint8_t pressed, int neutral);
/* Last native gesture ID, or -1 with no gesture active. */
SK_API int SK_CALL sk_character_gesture(SkSession* session);

/* Skitching: hold the skater onto a moving vehicle. Each engine step pulls
 * the board toward velocity[3] (host units/s) plus gain (1/s) x its
 * horizontal distance from target[3] (host space), by at most max_accel
 * (host units/s^2: the grip), the skater with it, and steers the board along
 * heading[3] (Skate doesn't see RB or the left stick's x while towed). Call
 * every host frame while held (never waited on); target NULL lets go. */
SK_API int SK_CALL sk_set_tow(SkSession* session, const float* target, const float* velocity, const float* heading,
                              float gain, float max_accel);

/* Options that apply right away (the next engine step). Difficulty is
 * "easy", "normal" or "hardcore"; camera low nonzero = Skate 3's Low ("OG")
 * camera, zero = High; trucks 0 loosest .. 1 tightest (stock 0.7). */
SK_API int SK_CALL sk_set_difficulty(SkSession* session, const char* difficulty);
SK_API int SK_CALL sk_set_camera(SkSession* session, int low);
SK_API int SK_CALL sk_set_trucks(SkSession* session, float tightness);
/* Skate 3's stance: goofy nonzero (right foot forward), zero regular (left
 * foot forward). Call while not skating; it lasts until changed. */
SK_API int SK_CALL sk_set_stance(SkSession* session, int goofy);
/* Authored posture profile: 1 Stiff, 2 Slouch, 3 Buff; invalid values fail. */
SK_API int SK_CALL sk_set_posture(SkSession* session, int profile);
SK_API float SK_CALL sk_period(SkSession* session); /* seconds; -1 on failure */
SK_API int SK_CALL sk_set_aspect_ratio(SkSession* session, float aspect_ratio);

/* Replays (Skate 3's replay editor): the engine keeps its camera's view of
 * the last 30 s of ticks. sk_replay_span: the first recorded tick and how
 * many. sk_replay_cameras: every recorded tick's camera, oldest first, filmed
 * by camera 0 (the gameplay camera as it was) or 1-4 (Skate 3's replay
 * cameras replay01..04: left, top, right, reverse ground shots with their air
 * and wipeout shots), up to max written; returns how many there are, or -1.
 * Cameras 1-4 take tens of ms: call when a replay opens or its camera
 * changes. sk_replay_clear: forget the recording. */
SK_API int SK_CALL sk_replay_span(SkSession* session, uint64_t* first_tick, uint32_t* ticks);
SK_API int SK_CALL sk_replay_cameras(SkSession* session, int camera, SkReplayCamera* out, uint32_t max);
SK_API int SK_CALL sk_replay_clear(SkSession* session);
/* Replays: the board's joints where the skater holds it now (16 floats
 * each, column-major, host world), up to max; returns how many there are.
 * sk_board_pose_joints poses the board from joints as sk_board_joints wrote
 * them (count of them), into out as sk_board_pose does. Call sk_board_mesh
 * first. */
/* Bind-mesh joint pivots: 3 floats each; query count with NULL, 0. */
SK_API int SK_CALL sk_board_pivots(SkSession* session, float* out, uint32_t max);
SK_API int SK_CALL sk_board_joints(SkSession* session, float* out, uint32_t max);
SK_API int SK_CALL sk_board_pose_joints(SkSession* session, const float* joints, uint32_t count, float* out, uint32_t max_vertices);

/* Latest pose, refreshed by sk_activate, sk_update and sk_step. */
SK_API int SK_CALL sk_get_pose(SkSession* session, SkPose* out);
/* Up to max_bones matrices (16 floats each, column-major, Skate skater
 * space). Returns how many were copied. */
SK_API int SK_CALL sk_get_bones(SkSession* session, float* out, uint32_t max_bones);
SK_API const char* SK_CALL sk_bone_name(SkSession* session, uint32_t index);
SK_API const char* SK_CALL sk_state(SkSession* session);
SK_API int SK_CALL sk_controller(SkSession* session); /* pad 0-3, or -1 */

/* As of the last engine step (sk_update, sk_step, sk_activate). */
SK_API int SK_CALL sk_feedback(SkSession* session, SkFeedback* out);
SK_API int SK_CALL sk_score(SkSession* session, SkScore* out);
SK_API int SK_CALL sk_marker(SkSession* session, SkMarker* out);

SK_API const char* SK_CALL sk_last_error(void);

/* The engine's next diagnostic note (e.g. a guard caught a NaN skeleton
 * frame, naming the bad input), NUL-terminated in out (cut to max bytes).
 * Returns its length, 0 when there is none. */
SK_API int SK_CALL sk_take_note(char* out, uint32_t max);

#ifdef __cplusplus
}
#endif

#endif /* SKATE_FFI_H */
