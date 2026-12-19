// Loads skate_ffi.dll at runtime and binds its functions, so a missing or
// broken DLL becomes a logged message instead of the game refusing to start.
#pragma once

#include <windows.h>
#include <string>

#define SK_API // declarations only: every call goes through the pointers below
#include "../../skate-ffi/include/skate_ffi.h"

struct SkateApi {
    decltype(&sk_session_new_mode) session_new_mode = nullptr;
    decltype(&sk_session_free) session_free = nullptr;
    decltype(&sk_install_collision) install_collision = nullptr;
    decltype(&sk_install_world) install_world = nullptr;
    decltype(&sk_queue_world) queue_world = nullptr;
    decltype(&sk_world_info) world_info = nullptr;
    decltype(&sk_foot_support) foot_support = nullptr;
    decltype(&sk_push_state) push_state = nullptr;
    decltype(&sk_pose_contacts) pose_contacts = nullptr;
    decltype(&sk_ground_plant) ground_plant = nullptr;
    decltype(&sk_replay_grips) replay_grips = nullptr;
    decltype(&sk_preparing_pop) preparing_pop = nullptr;
    decltype(&sk_rig_setup) rig_setup = nullptr;
    decltype(&sk_rig_pose) rig_pose = nullptr;
    decltype(&sk_rig_facing) rig_facing = nullptr;
    decltype(&sk_rig_tuning) rig_tuning = nullptr;
    decltype(&sk_rig_debug) rig_debug = nullptr;
    decltype(&sk_board_pivots) board_pivots = nullptr;
    decltype(&sk_board_mesh) board_mesh = nullptr;
    decltype(&sk_board_pose) board_pose = nullptr;
    decltype(&sk_activate) activate = nullptr;
    decltype(&sk_set_velocity) set_velocity = nullptr;
    decltype(&sk_knock) knock = nullptr;
    decltype(&sk_update) update = nullptr;
    decltype(&sk_update_async) update_async = nullptr;
    decltype(&sk_set_input_filter) set_input_filter = nullptr;
    decltype(&sk_set_character_gestures) set_character_gestures = nullptr;
    decltype(&sk_character_gesture) character_gesture = nullptr;
    decltype(&sk_character_state) character_state = nullptr;
    decltype(&sk_set_tow) set_tow = nullptr;
    decltype(&sk_step) step = nullptr;
    decltype(&sk_suspend_input) suspend_input = nullptr;
    decltype(&sk_period) period = nullptr;
    decltype(&sk_set_aspect_ratio) set_aspect_ratio = nullptr;
    decltype(&sk_get_pose) get_pose = nullptr;
    decltype(&sk_get_bones) get_bones = nullptr;
    decltype(&sk_bone_name) bone_name = nullptr;
    decltype(&sk_state) state = nullptr;
    decltype(&sk_controller) controller = nullptr;
    decltype(&sk_feedback) feedback = nullptr;
    decltype(&sk_score) score = nullptr;
    decltype(&sk_marker) marker = nullptr;
    decltype(&sk_set_difficulty) set_difficulty = nullptr;
    decltype(&sk_set_camera) set_camera = nullptr;
    decltype(&sk_set_trucks) set_trucks = nullptr;
    decltype(&sk_set_stance) set_stance = nullptr;
    decltype(&sk_set_posture) set_posture = nullptr;
    decltype(&sk_objects_load) objects_load = nullptr;
    decltype(&sk_objects_triangles) objects_triangles = nullptr;
    decltype(&sk_objects_set) objects_set = nullptr;
    decltype(&sk_last_error) last_error = nullptr;
    decltype(&sk_take_note) take_note = nullptr;
    decltype(&sk_replay_span) replay_span = nullptr; // replays
    decltype(&sk_replay_cameras) replay_cameras = nullptr;
    decltype(&sk_replay_clear) replay_clear = nullptr;
    decltype(&sk_board_joints) board_joints = nullptr;
    decltype(&sk_board_pose_joints) board_pose_joints = nullptr;

    // Returns an empty string on success, otherwise what went wrong.
    std::string Load(const std::wstring& path) {
        HMODULE dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!dll) {
            return "could not load skate_ffi.dll (Windows error " + std::to_string(GetLastError()) + ")";
        }
        std::string missing;
        auto bind = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(dll, name));
            if (!fn) missing += std::string(missing.empty() ? "" : ", ") + name;
        };
        bind(session_new_mode, "sk_session_new_mode");
        bind(session_free, "sk_session_free");
        bind(install_collision, "sk_install_collision");
        bind(install_world, "sk_install_world");
        bind(queue_world, "sk_queue_world");
        bind(world_info, "sk_world_info");
        bind(foot_support, "sk_foot_support");
        bind(push_state, "sk_push_state");
        bind(pose_contacts, "sk_pose_contacts");
        bind(ground_plant, "sk_ground_plant");
        bind(replay_grips, "sk_replay_grips");
        bind(preparing_pop, "sk_preparing_pop");
        bind(rig_setup, "sk_rig_setup");
        bind(rig_pose, "sk_rig_pose");
        bind(rig_facing, "sk_rig_facing");
        bind(rig_tuning, "sk_rig_tuning");
        bind(rig_debug, "sk_rig_debug");
        bind(board_pivots, "sk_board_pivots");
        bind(board_mesh, "sk_board_mesh");
        bind(board_pose, "sk_board_pose");
        bind(activate, "sk_activate");
        bind(set_velocity, "sk_set_velocity");
        bind(knock, "sk_knock");
        bind(update, "sk_update");
        bind(update_async, "sk_update_async");
        bind(set_input_filter, "sk_set_input_filter");
        bind(set_character_gestures, "sk_set_character_gestures");
        bind(character_gesture, "sk_character_gesture");
        bind(character_state, "sk_character_state");
        bind(set_tow, "sk_set_tow");
        bind(step, "sk_step");
        bind(suspend_input, "sk_suspend_input");
        bind(period, "sk_period");
        bind(set_aspect_ratio, "sk_set_aspect_ratio");
        bind(get_pose, "sk_get_pose");
        bind(get_bones, "sk_get_bones");
        bind(bone_name, "sk_bone_name");
        bind(state, "sk_state");
        bind(controller, "sk_controller");
        bind(feedback, "sk_feedback");
        bind(score, "sk_score");
        bind(marker, "sk_marker");
        bind(set_difficulty, "sk_set_difficulty");
        bind(set_camera, "sk_set_camera");
        bind(set_trucks, "sk_set_trucks");
        bind(set_stance, "sk_set_stance");
        bind(set_posture, "sk_set_posture");
        bind(objects_load, "sk_objects_load");
        bind(objects_triangles, "sk_objects_triangles");
        bind(objects_set, "sk_objects_set");
        bind(last_error, "sk_last_error");
        bind(take_note, "sk_take_note");
        bind(replay_span, "sk_replay_span");
        bind(replay_cameras, "sk_replay_cameras");
        bind(replay_clear, "sk_replay_clear");
        bind(board_joints, "sk_board_joints");
        bind(board_pose_joints, "sk_board_pose_joints");
        if (!missing.empty()) {
            return "skate_ffi.dll is missing functions (wrong version?): " + missing;
        }
        return {};
    }
};
