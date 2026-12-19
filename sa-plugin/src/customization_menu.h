// Included by main.cpp after the skate, input and HUD helpers.
void LoadCustomization() {
    std::wstring ini = g_dir + L"\\SanAnskateas.ini";
    for (int row = 0; row < KitRows; ++row) {
        const wchar_t* key = kKitKeys[row];
        if (!key) continue;
        int fallback = g_kit.choice[row];
        if (row < SkaterOutfit) {
            unsigned int legacy = GetPrivateProfileIntW(L"Customization", kLegacyGestureKeys[row], UINT_MAX, ini.c_str());
            if (legacy < std::size(kLegacyGestures)) fallback = kLegacyGestures[legacy];
        }
        unsigned int value = GetPrivateProfileIntW(L"Customization", key, fallback, ini.c_str());
        if (value < static_cast<unsigned int>(kKitChoices[row])) g_kit.choice[row] = static_cast<int>(value);
    }
}

void KitNote(const char* text) {
    g_kit.note = text;
    g_kit.noteUntil = GetTickCount64() + 2600;
}

bool SaveKitChoice(int row, int choice) {
    // Automated game tests exercise the same menu without saving to the user's INI.
    return g_test.enabled || WritePrivateProfileStringW(L"Customization", kKitKeys[row],
            std::to_wstring(choice).c_str(), (g_dir + L"\\SanAnskateas.ini").c_str());
}

CPedClothesDesc* CustomizableClothes(CPlayerPed* ped) {
    if (!ped || ped->m_nModelIndex != 0 || !ped->m_pPlayerData) return nullptr;
    return ped->m_pPlayerData->m_pPedClothesDesc;
}

bool ChangeOutfit(CPlayerPed* ped, int selected) {
    auto* clothes = CustomizableClothes(ped);
    if (!clothes || clothes->m_anModelKeys[CLOTHES_MODEL_SPECIAL]) {
        KitNote("Outfit unavailable in this disguise.");
        return false;
    }
    if (CTheScripts::IsPlayerOnAMission()) {
        KitNote("Outfits can be changed in free roam.");
        return false;
    }
    constexpr int modelSlots[] = {CLOTHES_MODEL_TORSO, CLOTHES_MODEL_LEGS, CLOTHES_MODEL_SHOES};
    constexpr int textureSlots[] = {CLOTHES_TEXTURE_TORSO, CLOTHES_TEXTURE_LEGS, CLOTHES_TEXTURE_SHOES};
    if (!g_kit.clothesSaved) {
        for (int i = 0; i < 3; ++i) {
            g_kit.originalModels[i] = clothes->m_anModelKeys[modelSlots[i]];
            g_kit.originalTextures[i] = clothes->m_anTextureKeys[textureSlots[i]];
        }
        g_kit.clothesSaved = true;
    }
    if (selected == 0) {
        for (int i = 0; i < 3; ++i) {
            clothes->m_anModelKeys[modelSlots[i]] = g_kit.originalModels[i];
            clothes->m_anTextureKeys[textureSlots[i]] = g_kit.originalTextures[i];
        }
    } else {
        const Outfit& outfit = kOutfits[selected];
        const ClothingPiece pieces[] = {outfit.top, outfit.pants, outfit.shoes};
        for (int i = 0; i < 3; ++i) {
            clothes->SetTextureAndModel(pieces[i].texture, pieces[i].model, textureSlots[i]);
        }
    }
    CClothes::RebuildPlayer(ped, true);
    if (g_skate.active) {
        g_rig.ready = false;
        SetupRig(ped);
    }
    KitNote("Save your game to keep it.");
    Log("Customization: outfit %s", kOutfits[selected].name);
    return true;
}

const char* GestureBlockReason(CPlayerPed* ped) {
    if (!g_skate.active || !ped || ped != g_skate.ped) return "GTA owns player";
    if (!g_cfg.animate || !g_rig.ready) return "rig unavailable";
    if (g_skitch.holding || g_skitch.grab > 0.f) return "skitch owns hand";
    if (g_aim.active || g_aim.reload > 0.f || g_aim.throwW > 0.f) return "weapon action";
    const auto& weapon = ped->m_aWeapons[ped->m_nSelectedWepSlot];
    if (weapon.m_eWeaponType != WEAPONTYPE_UNARMED) return "armed";
    SkFeedback feedback{};
    if (g_api.feedback(g_session, &feedback) < 0) return "feedback unavailable";
    return gesture_input::GameplayState(feedback.state) ? nullptr : "bail/reset/non-gameplay";
}

bool CanGesture(CPlayerPed* ped) { return !GestureBlockReason(ped); }

bool CanPreviewGesture(CPlayerPed* ped) {
    if (!CanGesture(ped)) return false;
    SkFeedback f{};
    return g_api.feedback(g_session, &f) == 0 &&
        (((f.state >= 100 && f.state <= 105) && f.wheels >= 2) || f.state == 500);
}

gesture_input::Router g_gestureInput;
struct CharacterTrace {
    unsigned char held = 0, pressed = 0;
    const char* reason = "initial";
    SkCharacterState previous{};
    unsigned char previousHeld = 0, previousPressed = 0;
    const char* previousReason = nullptr;
    bool have = false;
    unsigned lines = 0;
    ULONGLONG last = 0;
} g_characterTrace;

void TraceCharacter() {
    static const bool requested = [] {
        char flag[8]{};
        return GetEnvironmentVariableA("SK_CHARACTER_TRACE", flag, sizeof flag) == 1 && flag[0] == '1';
    }();
    if (!g_test.enabled && !requested) return;
    if (!g_skate.active || g_characterTrace.lines >= 2400) return;
    SkCharacterState c{};
    if (g_api.character_state(g_session, &c) < 0) return;
    auto& t = g_characterTrace;
    if (t.have && !std::memcmp(&c, &t.previous, sizeof c) && t.held == t.previousHeld &&
        t.pressed == t.previousPressed && t.reason == t.previousReason) return;
    const auto now = GetTickCount64();
    if (t.have && now - t.last < 100) return; // bounded transition samples, at most 10/s
    Log("Character: state=%u category=%u board=%u hands=%u/%u channels=%02X flags=%02X endCalls=%u gesture=%d stage=%d owner=%d dir=%d input=%X/%X gate=%s",
        c.state,c.filtered_state,c.board_held,c.busy_hands[0],c.busy_hands[1],c.channels,c.flags,c.end_calls,
        c.gesture,c.stage,c.hands,c.direction,t.held,t.pressed,t.reason ? t.reason : "native");
    t.previous=c; t.previousHeld=t.held; t.previousPressed=t.pressed; t.previousReason=t.reason;
    t.have=true; t.last=now; ++t.lines;
}

void SendCharacterInput(unsigned char held, unsigned char pressed, bool preview = false) {
    g_characterTrace.held = held;
    g_characterTrace.pressed = pressed;
    uint8_t selections[4];
    for (int i = 0; i < SkaterOutfit; ++i) selections[i] = static_cast<uint8_t>(std::max(0, g_kit.choice[i] - 1));
    g_api.set_character_gestures(g_session, selections, held, pressed, preview ? 1 : 0);
}

int ObserveNativeGesture() {
    int id = g_api.character_gesture(g_session);
    if (id >= 0 && id + 1 < static_cast<int>(std::size(kGestureNames)) && id != g_kit.publishedGesture) {
        Log("Customization: native gesture %s (id %d)", kGestureNames[id + 1], id);
    }
    g_kit.publishedGesture = id;
    TraceCharacter();
    return id;
}

void AdvanceGesturePreview() {
    if (g_kit.previewRow < 0) return;
    ULONGLONG now = GetTickCount64();
    ULONGLONG age = now - g_kit.previewAt;
    unsigned char button = static_cast<unsigned char>(1 << g_kit.previewRow);
    SendCharacterInput(age < 500 ? button : 0, g_kit.previewStarted ? 0 : button, true);
    g_kit.previewStarted = true;
    int steps = g_api.update_async(g_session, CTimer::ms_fTimeStep / 50.f);
    if (steps < 0 || (steps > 0 && g_api.get_pose(g_session, &g_skate.pose) < 0)) {
        Log("Customization: gesture preview failed: %s", g_api.last_error());
        KitNote("Gesture preview could not play.");
        g_kit.previewRow = -1;
    } else if (ObserveNativeGesture() < 0 && age > 800) {
        g_kit.previewRow = -1;
    } else if (age > 4500) {
        g_kit.previewRow = -1;
    }
    if (g_kit.previewRow < 0) {
        g_api.suspend_input(g_session);
        g_kit.publishedGesture = -1;
    }
}

bool UpdateCustomization(CPlayerPed* ped, bool ready) {
    XINPUT_GAMEPAD pad{};
    if (g_test.enabled) pad.wButtons = g_aim.testButtons;
    const bool read = g_test.enabled || ReadDropPad(pad);
    const WORD held = read ? pad.wButtons : 0;
    const WORD pressed = held & ~g_kit.buttons;
    g_kit.buttons = held;
    g_kit.gesturePressed = false;

    auto* clothes = CustomizableClothes(ped);
    if (clothes != g_kit.clothes) {
        g_kit.clothes = clothes;
        g_kit.clothesSaved = false;
        g_kit.choice[SkaterOutfit] = 0;
    }
    bool riding = g_skate.active && ped == g_skate.ped;
    bool allowed = ready && read && (riding || !g_skate.active) && !Blocker(ped).why &&
                   !g_replay.active && !g_drop.open && !TheCamera.m_bWideScreenOn;
    const bool chord = (held & XINPUT_GAMEPAD_LEFT_SHOULDER) && (pressed & XINPUT_GAMEPAD_BACK);
    constexpr WORD modifiers = XINPUT_GAMEPAD_RIGHT_THUMB | XINPUT_GAMEPAD_LEFT_THUMB |
                               XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER;
    uint8_t assignments = 0;
    for (int i=0; i<SkaterOutfit; ++i) if (g_kit.choice[i]) assignments |= static_cast<uint8_t>(1 << i);
    const char* block = GestureBlockReason(ped);
    g_characterTrace.reason = !allowed ? "UI/blocker/controller" : g_kit.open || chord ? "customization" :
        (held & modifiers) ? "modifier chord" : block;
    const auto gestureInput = g_gestureInput.Update(static_cast<uint8_t>(held & 15), assignments,
        allowed && riding && !g_kit.open && !chord && !(held & modifiers) && !block);
    if (!allowed) {
        g_kit.open = false;
        g_kit.previewRow = -1;
        g_kit.publishedGesture = -1;
        if (riding) SendCharacterInput(0, 0);
        return false;
    }

    if (g_kit.open || chord) {
        bool opening = !g_kit.open;
        bool closing = !opening && (chord || (pressed & XINPUT_GAMEPAD_B));
        if (opening || closing) {
            g_kit.open = opening;
            g_kit.previewRow = -1;
            g_kit.publishedGesture = -1;
            if (riding) g_api.suspend_input(g_session);
            if (held & XINPUT_GAMEPAD_BACK) g_replay.backHeld = true;
            else if (closing) g_replay.backHeld = false;
            Log("Customization: menu %s", opening ? "opened" : "closed");
            return true;
        }

        if (held & XINPUT_GAMEPAD_BACK) g_replay.backHeld = true;
        if (pressed & XINPUT_GAMEPAD_DPAD_UP) g_kit.row = (g_kit.row + KitRows - 1) % KitRows;
        if (pressed & XINPUT_GAMEPAD_DPAD_DOWN) g_kit.row = (g_kit.row + 1) % KitRows;
        int row = g_kit.row;
        int direction = (pressed & XINPUT_GAMEPAD_DPAD_LEFT) ? -1 : (pressed & XINPUT_GAMEPAD_DPAD_RIGHT) ? 1 : 0;
        if (direction) {
            int count = kKitChoices[row];
            int selected = (g_kit.choice[row] + count + direction) % count;
            if (row == SkaterOutfit ? ChangeOutfit(ped, selected) : SaveKitChoice(row, selected)) {
                g_kit.choice[row] = selected;
                if (row != SkaterOutfit) Log("Customization: row %d option %d", row, selected);
            } else if (row != SkaterOutfit) {
                KitNote("Could not save this setting.");
            }
        }
        if ((pressed & XINPUT_GAMEPAD_X) && row < SkaterOutfit && g_kit.choice[row] != 0) {
            if (!CanPreviewGesture(ped)) {
                KitNote("Preview standing or riding, unarmed.");
            } else {
                SkFeedback previewFeedback{};
                g_api.feedback(g_session, &previewFeedback);
                const float* speed = previewFeedback.state == 500 ? previewFeedback.rider_velocity : g_skate.pose.velocity;
                if (speed[0] * speed[0] + speed[1] * speed[1] + speed[2] * speed[2] > 0.16f) {
                    KitNote("Stop moving to preview.");
                } else {
                    g_api.suspend_input(g_session);
                    g_kit.previewRow = row;
                    g_kit.previewAt = GetTickCount64();
                    g_kit.previewStarted = false;
                    g_kit.publishedGesture = -1;
                    Log("Customization: preview requested for %s", kGestureNames[g_kit.choice[row]]);
                }
            }
        }
        return true;
    }

    if (riding) {
        // A configured unarmed D-pad press belongs to gestures even when the
        // native graph refuses it; refusal must not unexpectedly select a gun.
        g_kit.gesturePressed = !(held & modifiers) &&
            ped->m_aWeapons[ped->m_nSelectedWepSlot].m_eWeaponType == WEAPONTYPE_UNARMED &&
            (pressed & assignments) != 0;
        SendCharacterInput(gestureInput.held, gestureInput.pressed);
    }
    return false;
}

void DrawCustomization() {
    if (FrontEndMenuManager.m_bMenuActive || CCutsceneMgr::ms_running) return;
    const float u = std::min(SCREEN_HEIGHT / 448.f, SCREEN_WIDTH / 465.f);
    const float width = 280.f * u;
    const float x = 18.f * u, y = (SCREEN_HEIGHT - 330.f * u) * 0.5f;
    const CRGBA ink(16, 24, 32, 249), line(51, 60, 68, 255);
    const CRGBA white(248, 245, 236, 255), dim(188, 198, 203, 255), orange(255, 177, 99, 255);
    auto box = [&](float l, float t, float r, float b, CRGBA color) {
        Box(x + l * u, y + t * u, x + r * u, y + b * u, color);
    };
    auto label = [&](float l, float t, float size, const char* text, CRGBA color, eFontAlignment align = ALIGN_LEFT) {
        Text(x + l * u, y + t * u, size, text, color, align, FONT_MENU, u);
    };
    box(0, 0, 280, 282, ink);
    box(0, 0, 280, 3, orange);
    label(13, 12, 1.02f, "SKATE CUSTOMIZATION", white);
    box(12, 36, 268, 37, line);
    label(13, 42, 0.68f, "GESTURES", orange);
    label(267, 42, 0.62f, "D-pad while skating", dim, ALIGN_RIGHT);
    for (int i = 0; i < KitRows; ++i) {
        float top = i < SkaterOutfit ? 56.f + i * 20.f : 153.f + (i - SkaterOutfit) * 20.f;
        bool active = g_kit.row == i;
        if (active) {
            box(10, top, 270, top + 18, CRGBA(62, 58, 54, 255));
            box(10, top, 13, top + 18, orange);
        }
        label(18, top + 2.5f, 0.71f, kKitRows[i], active ? white : dim);
        int choice = g_kit.choice[i];
        const char* value = i < SkaterOutfit ? kGestureNames[choice] : i == SkaterOutfit
                            ? kOutfits[choice].name : kBoardColors[choice].name;
        label(260, top + 2.5f, 0.72f, value, active ? orange : white, ALIGN_RIGHT);
    }
    box(12, 138, 268, 139, line);
    label(13, 141, 0.68f, "GEAR", orange);
    box(12, 217, 268, 218, line);
    float scale = 0.71f / buttons::HudTextScale();
    buttons::Rich("{UP} {DOWN} Select    {LEFT} {RIGHT} Change", x + 13 * u, y + 225 * u, scale, u, white, width, true);
    bool preview = g_kit.row < SkaterOutfit && g_kit.choice[g_kit.row] != 0;
    buttons::Rich(preview ? "{X} Preview    {B} Close" : "{B} Close", x + 13 * u, y + 246 * u,
                  scale, u, white, width, true);
    if (GetTickCount64() < g_kit.noteUntil) label(13, 264, 0.65f, g_kit.note.c_str(), orange);
    CFont::DrawFonts();
}
