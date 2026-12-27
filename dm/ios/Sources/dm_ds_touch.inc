// dm_ds_touch.inc — hard core 2 phone controls (Dark Souls Remastered,
// title 01004AB00A260000). Included by the classic-engine overlay inside
// DmGamepad's @implementation (scripts/build_tonton_ios.py), so it can use
// the pad's ivars (_owner, _controls, _padOff), shape()/label() and
// publish(). DM_DS_TOUCH=0 restores the stock pad exactly: every hook
// below is gated on dsEnabled and otherwise falls through untouched.
// DM_DS_TOUCH=1 forces it on another title; unset = on only for this
// title. Camera: bazomba delta model (see below); DM_DS_CAM_SENS
// multiplier default 1.8 (bazomba Look slider default), DM_DS_CAM_K
// axis gain default 1800 (derivation in BUILD-NOTES).
//
// Layout (big labelled keys, 1.3x hit radius, multi-touch: stick +
// camera + button at once, ownership locked at touch-down):
//   ATK=R  ROLL=A  HEAVY=ZR  BLOCK=L  PARRY=ZL  USE=B  ITEM=Y
//   LOCK=RS  MENU=Plus  small: minus, 2H=X, L3, small D-pad.
//   Menus: USE (B) confirms, ROLL (A) goes back, as the game maps them.
//   Dynamic left stick: touch the left-bottom area, the stick centres
//   where the finger lands. Camera: bazomba delta model (tmp369
//   ios_touch.cpp/ios_input.cpp): per move event dx = x - lastX,
//   dy = y - lastY (pt, anchor = last event), summed into a pool.
//   Bazomba polls that pool once per game frame; here the guest only
//   reads the current published axis level (hle_hid fill(), no axis
//   history/latch), so a one-tick impulse from the old 60 Hz NSTimer
//   drain could fall between two guest reads (delta lost, rx=0 at
//   sample) or be read twice when guest fps != timer rate / phase
//   drifts -- the choppy view. So the drain runs on a CADisplayLink
//   (vsync phase, as close to the guest frame as the touch side can
//   get; dsTick's timer is now only its bootstrap/watchdog) and
//   publishes a velocity LEVEL, not an impulse: each display frame
//   releases dt/H of the pool (H = 2 display frames), axis =
//   clamp(K * SENS * pool / (60 * H)) held until the next frame.
//   Steady drag gives the same gain as before (full at 606 pt/s at
//   SENS 1.8); a guest reading at any rate/phase samples the smoothed
//   velocity, so missed/double reads no longer lose or double delta.
//   No radius/deadzone/inertia: still finger or lift -> pool decays
//   to exactly 0 within ~4 frames and the camera freezes/stops.
//   Saturated excess stays queued as remainder (never discarded),
//   fractional remainder carried in the pool.
//   One view touch, buttons own their touches (no slide-aim).
//   Diamond/shoulders hidden.
//
// Controls editor (EDIT pill, top row): movable scrollable panel;
// drag any control (stick, D-pad, buttons, combos, EDIT/HIDE pills)
// to move it, selected-control size/opacity sliders, Visible/Turbo/
// Hold switches, global sliders (left-stick sens, camera sens =
// DM_DS_CAM_SENS, button size, button opacity, turbo Hz, default
// 15), custom combo buttons from text (L+R, ATK+ROLL; our labels or
// guest names), reset sliders/positions/all. HIDE pill hides every
// control (itself stays faint as SHOW). Layout+flags+combos+sliders
// persist in Documents/dm_controls_layout.tsv (atomic write); no or
// corrupt file = the layout above exactly. No game input fires
// while editing: entering releases every held button/latch, axes
// publish zero, camera pool is dropped. SETTINGS (front_ios, above
// the pad) is untouched and stays tappable over the panel.

enum { DS_C_BTN = 20, DS_C_DPAD, DS_C_STICK, DS_C_CAM, DS_C_DRAG };
enum { DS_ATK, DS_ROLL, DS_HEAVY, DS_BLOCK, DS_PARRY, DS_USE, DS_ITEM,
       DS_LOCK, DS_MENU, DS_MINUS, DS_2H, DS_L3, DS_N };
enum { DS_STICK_ID = DS_N, DS_DPAD_ID, DS_COMBO0, DS_MAXCOMBO = 12,
       DS_MAXCTL = DS_COMBO0 + DS_MAXCOMBO, DS_EDIT_ID = 60, DS_HIDE_ID = 61 };
static const int ds_bit[DS_N] = { B_R, B_A, B_ZR, B_L, B_ZL, B_B, B_Y,
                                  B_RS, B_PLUS, B_MINUS, B_X, B_LS };
static NSString *const ds_name[DS_N] = { @"ATK", @"ROLL", @"HEAVY", @"BLOCK",
    @"PARRY", @"USE", @"ITEM", @"LOCK", @"MENU", @"-", @"2H", @"L3" };

// ---- editor state (defaults = the decent layout above, exactly) ----
// Per control id (buttons, stick, D-pad, combo slots): position as a
// fraction of the pad bounds (haspos NO = default geometry), size and
// opacity multipliers, hidden/turbo/hold flags. Globals multiply in.
static float ds_ctl_fx[DS_MAXCTL], ds_ctl_fy[DS_MAXCTL];
static float ds_ctl_scale[DS_MAXCTL], ds_ctl_opacity[DS_MAXCTL];
static BOOL ds_ctl_haspos[DS_MAXCTL], ds_ctl_hidden[DS_MAXCTL];
static BOOL ds_ctl_turbo[DS_MAXCTL], ds_ctl_hold[DS_MAXCTL];
static BOOL ds_combo_used[DS_MAXCOMBO];
static uint64_t ds_combo_mask[DS_MAXCOMBO];
static char ds_combo_text[DS_MAXCOMBO][40];
static float ds_g_stick_sens = 1, ds_g_cam_sens, ds_g_scale = 1;
static float ds_g_opacity = 1, ds_g_turbo_hz = 15;
static BOOL ds_all_hidden, ds_state_loaded;
static float ds_ui_fx[2], ds_ui_fy[2]; static BOOL ds_ui_haspos[2];   // EDIT, HIDE
static const char *ds_ctl_file[DS_COMBO0] = { "ATK", "ROLL", "HEAVY", "BLOCK",
    "PARRY", "USE", "ITEM", "LOCK", "MENU", "-", "2H", "L3", "STICK", "DPAD" };
static float ds_clampf(float v, float lo, float hi) {
    return v < lo ? lo : v > hi ? hi : v;
}
static float ds_env_cam_sens(void) {   // DM_DS_CAM_SENS, default 1.8
    const char *e = getenv("DM_DS_CAM_SENS");
    float v = e && atof(e) > 0 ? (float)atof(e) : 1.8f;
    return ds_clampf(v, 0.25f, 6);
}
static void ds_state_defaults(void) {
    for (int i = 0; i < DS_MAXCTL; i++) {
        ds_ctl_fx[i] = ds_ctl_fy[i] = -1;
        ds_ctl_scale[i] = ds_ctl_opacity[i] = 1;
        ds_ctl_haspos[i] = ds_ctl_hidden[i] = NO;
        ds_ctl_turbo[i] = ds_ctl_hold[i] = NO;
    }
    for (int i = 0; i < DS_MAXCOMBO; i++) {
        ds_combo_used[i] = NO; ds_combo_mask[i] = 0; ds_combo_text[i][0] = 0;
    }
    ds_g_stick_sens = ds_g_scale = ds_g_opacity = 1;
    ds_g_cam_sens = ds_env_cam_sens(); ds_g_turbo_hz = 15;
    ds_all_hidden = NO;
    ds_ui_fx[0] = ds_ui_fy[0] = ds_ui_fx[1] = ds_ui_fy[1] = -1;
    ds_ui_haspos[0] = ds_ui_haspos[1] = NO;
}
static NSString *ds_layout_path(void) {
    NSString *docs = NSSearchPathForDirectoriesInDomains(
        NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    return docs ? [docs stringByAppendingPathComponent:@"dm_controls_layout.tsv"] : nil;
}
static BOOL ds_parse_float(NSString *t, float lo, float hi, float *out) {
    if (!t.length) return NO;
    char *end = NULL; double v = strtod(t.UTF8String, &end);
    if (end == t.UTF8String || *end || !isfinite(v) || v < lo || v > hi) return NO;
    *out = (float)v; return YES;
}
static BOOL ds_parse_flag(NSString *t, BOOL *out) {
    if ([t isEqual:@"0"]) { *out = NO; return YES; }
    if ([t isEqual:@"1"]) { *out = YES; return YES; }
    return NO;
}
static BOOL ds_parse_pos(NSString *tx, NSString *ty, float *fx, float *fy, BOOL *has) {
    if (!ds_parse_float(tx, -1, 1, fx) || !ds_parse_float(ty, -1, 1, fy)) return NO;
    if (*fx == -1 && *fy == -1) { *has = NO; return YES; }
    if (*fx < 0 || *fy < 0) return NO;
    *has = YES; return YES;
}
static uint64_t ds_known_mask(void) {
    uint64_t m = (1ull << B_UP) | (1ull << B_DOWN) | (1ull << B_LEFT) | (1ull << B_RIGHT);
    for (int i = 0; i < DS_N; i++) m |= 1ull << ds_bit[i];
    return m;
}
static int ds_combo_count(void) {
    int n = 0; for (int i = 0; i < DS_MAXCOMBO; i++) n += ds_combo_used[i] ? 1 : 0;
    return n;
}
// Strict parse into a temp copy; any bad line keeps the defaults whole.
static void ds_state_load_once(void) {
    if (ds_state_loaded) return;
    ds_state_loaded = YES;
    ds_state_defaults();
    NSString *path = ds_layout_path();
    NSString *body = path ? [NSString stringWithContentsOfFile:path
        encoding:NSUTF8StringEncoding error:nil] : nil;
    if (!body) {
        LOG("[ds-edit] no dm_controls_layout.tsv: default layout");
        return;
    }
    float t_fx[DS_MAXCTL], t_fy[DS_MAXCTL], t_sc[DS_MAXCTL], t_op[DS_MAXCTL];
    BOOL t_pos[DS_MAXCTL], t_hid[DS_MAXCTL], t_tur[DS_MAXCTL], t_hold[DS_MAXCTL];
    BOOL t_used[DS_MAXCOMBO]; uint64_t t_mask[DS_MAXCOMBO];
    char t_text[DS_MAXCOMBO][40];
    memcpy(t_fx, ds_ctl_fx, sizeof t_fx); memcpy(t_fy, ds_ctl_fy, sizeof t_fy);
    memcpy(t_sc, ds_ctl_scale, sizeof t_sc); memcpy(t_op, ds_ctl_opacity, sizeof t_op);
    memcpy(t_pos, ds_ctl_haspos, sizeof t_pos); memcpy(t_hid, ds_ctl_hidden, sizeof t_hid);
    memcpy(t_tur, ds_ctl_turbo, sizeof t_tur); memcpy(t_hold, ds_ctl_hold, sizeof t_hold);
    memcpy(t_used, ds_combo_used, sizeof t_used);
    memcpy(t_mask, ds_combo_mask, sizeof t_mask);
    memcpy(t_text, ds_combo_text, sizeof t_text);
    float g_stick = 1, g_cam = ds_g_cam_sens, g_scale = 1, g_op = 1, g_hz = 15;
    float ui_fx[2] = {-1, -1}, ui_fy[2] = {-1, -1}; BOOL ui_pos[2] = {NO, NO};
    BOOL all_hidden = NO;
    unsigned seen_slider = 0, seen_ctl = 0, seen_ui = 0; BOOL seen_all = NO;
    int combos = 0; BOOL ok = YES;
    NSArray<NSString *> *lines = [body componentsSeparatedByString:@"\n"];
    if (!lines.count || ![lines[0] isEqual:@"dm_controls_layout\t1"]) ok = NO;
    for (NSUInteger li = 1; ok && li < lines.count; li++) {
        NSString *line = lines[li];
        if ([line hasSuffix:@"\r"]) line = [line substringToIndex:line.length - 1];
        if (!line.length) { if (li == lines.count - 1) break; ok = NO; break; }
        NSArray<NSString *> *f = [line componentsSeparatedByString:@"\t"];
        if ([f[0] isEqual:@"slider"] && f.count == 3) {
            struct { const char *name; float lo, hi, *dst; } tab[5] = {
                {"stick_sens", 0.3f, 2.5f, &g_stick}, {"cam_sens", 0.25f, 6, &g_cam},
                {"global_scale", 0.6f, 1.6f, &g_scale},
                {"global_opacity", 0.15f, 1, &g_op}, {"turbo_hz", 5, 30, &g_hz}};
            int k = -1;
            for (int i = 0; i < 5; i++) if (!strcmp(f[1].UTF8String, tab[i].name)) k = i;
            if (k < 0 || (seen_slider & (1u << k)) ||
                !ds_parse_float(f[2], tab[k].lo, tab[k].hi, tab[k].dst)) ok = NO;
            else seen_slider |= 1u << k;
        } else if ([f[0] isEqual:@"all_hidden"] && f.count == 2 && !seen_all) {
            seen_all = ds_parse_flag(f[1], &all_hidden); ok = seen_all;
        } else if ([f[0] isEqual:@"ctl"] && f.count == 9) {
            int id = -1;
            for (int i = 0; i < DS_COMBO0; i++)
                if (!strcmp(f[1].UTF8String, ds_ctl_file[i])) id = i;
            if (id < 0 || (seen_ctl & (1u << id)) ||
                !ds_parse_pos(f[2], f[3], &t_fx[id], &t_fy[id], &t_pos[id]) ||
                !ds_parse_float(f[4], 0.5f, 2, &t_sc[id]) ||
                !ds_parse_float(f[5], 0.1f, 1, &t_op[id]) ||
                !ds_parse_flag(f[6], &t_hid[id]) ||
                !ds_parse_flag(f[7], &t_tur[id]) ||
                !ds_parse_flag(f[8], &t_hold[id])) ok = NO;
            else seen_ctl |= 1u << id;
        } else if ([f[0] isEqual:@"combo"] && f.count == 10 && combos < DS_MAXCOMBO) {
            int id = DS_COMBO0 + combos;
            char *end = NULL;
            unsigned long long mask = strtoull(f[2].UTF8String, &end, 10);
            NSCharacterSet *bad = [NSCharacterSet characterSetWithCharactersInString:
                @"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-"];
            BOOL text_ok = f[1].length >= 3 && f[1].length < 40 &&
                [f[1] rangeOfCharacterFromSet:bad.invertedSet].location == NSNotFound;
            if (!text_ok || end == f[2].UTF8String || *end || !mask ||
                (mask & ~ds_known_mask()) || __builtin_popcountll(mask) < 2 ||
                !ds_parse_pos(f[3], f[4], &t_fx[id], &t_fy[id], &t_pos[id]) ||
                !ds_parse_float(f[5], 0.5f, 2, &t_sc[id]) ||
                !ds_parse_float(f[6], 0.1f, 1, &t_op[id]) ||
                !ds_parse_flag(f[7], &t_hid[id]) ||
                !ds_parse_flag(f[8], &t_tur[id]) ||
                !ds_parse_flag(f[9], &t_hold[id])) ok = NO;
            else {
                t_used[combos] = YES; t_mask[combos] = mask;
                snprintf(t_text[combos], sizeof t_text[combos], "%s", f[1].UTF8String);
                combos++;
            }
        } else if ([f[0] isEqual:@"ui"] && f.count == 4) {
            int k = [f[1] isEqual:@"EDIT"] ? 0 : [f[1] isEqual:@"HIDE"] ? 1 : -1;
            if (k < 0 || (seen_ui & (1u << k)) ||
                !ds_parse_pos(f[2], f[3], &ui_fx[k], &ui_fy[k], &ui_pos[k])) ok = NO;
            else seen_ui |= 1u << k;
        } else ok = NO;
    }
    if (ok && (seen_slider != 0x1f || !seen_all ||
               seen_ctl != (1u << DS_COMBO0) - 1 || seen_ui != 0x3)) ok = NO;
    if (!ok) {
        LOG("[RED] [ds-edit] dm_controls_layout.tsv corrupt: default layout kept");
        return;
    }
    memcpy(ds_ctl_fx, t_fx, sizeof t_fx); memcpy(ds_ctl_fy, t_fy, sizeof t_fy);
    memcpy(ds_ctl_scale, t_sc, sizeof t_sc); memcpy(ds_ctl_opacity, t_op, sizeof t_op);
    memcpy(ds_ctl_haspos, t_pos, sizeof t_pos); memcpy(ds_ctl_hidden, t_hid, sizeof t_hid);
    memcpy(ds_ctl_turbo, t_tur, sizeof t_tur); memcpy(ds_ctl_hold, t_hold, sizeof t_hold);
    memcpy(ds_combo_used, t_used, sizeof t_used);
    memcpy(ds_combo_mask, t_mask, sizeof t_mask);
    memcpy(ds_combo_text, t_text, sizeof t_text);
    ds_g_stick_sens = g_stick; ds_g_cam_sens = g_cam; ds_g_scale = g_scale;
    ds_g_opacity = g_op; ds_g_turbo_hz = g_hz; ds_all_hidden = all_hidden;
    memcpy(ds_ui_fx, ui_fx, sizeof ui_fx); memcpy(ds_ui_fy, ui_fy, sizeof ui_fy);
    memcpy(ds_ui_haspos, ui_pos, sizeof ui_pos);
    LOG("[ds-edit] layout loaded: combos=%d all_hidden=%d cam_sens=%.2f turbo=%.0fHz",
        combos, ds_all_hidden, ds_g_cam_sens, ds_g_turbo_hz);
}
static void ds_state_save(const char *why) {
    ds_state_load_once();
    NSMutableString *s = [NSMutableString stringWithString:@"dm_controls_layout\t1\n"];
    [s appendFormat:@"slider\tstick_sens\t%.4f\n", ds_g_stick_sens];
    [s appendFormat:@"slider\tcam_sens\t%.4f\n", ds_g_cam_sens];
    [s appendFormat:@"slider\tglobal_scale\t%.4f\n", ds_g_scale];
    [s appendFormat:@"slider\tglobal_opacity\t%.4f\n", ds_g_opacity];
    [s appendFormat:@"slider\tturbo_hz\t%.4f\n", ds_g_turbo_hz];
    [s appendFormat:@"all_hidden\t%d\n", ds_all_hidden ? 1 : 0];
    for (int i = 0; i < DS_COMBO0; i++)
        [s appendFormat:@"ctl\t%s\t%.4f\t%.4f\t%.4f\t%.4f\t%d\t%d\t%d\n",
            ds_ctl_file[i], ds_ctl_haspos[i] ? ds_ctl_fx[i] : -1,
            ds_ctl_haspos[i] ? ds_ctl_fy[i] : -1, ds_ctl_scale[i], ds_ctl_opacity[i],
            ds_ctl_hidden[i] ? 1 : 0, ds_ctl_turbo[i] ? 1 : 0, ds_ctl_hold[i] ? 1 : 0];
    for (int i = 0; i < DS_MAXCOMBO; i++) if (ds_combo_used[i]) {
        int id = DS_COMBO0 + i;
        [s appendFormat:@"combo\t%s\t%llu\t%.4f\t%.4f\t%.4f\t%.4f\t%d\t%d\t%d\n",
            ds_combo_text[i], (unsigned long long)ds_combo_mask[i],
            ds_ctl_haspos[id] ? ds_ctl_fx[id] : -1, ds_ctl_haspos[id] ? ds_ctl_fy[id] : -1,
            ds_ctl_scale[id], ds_ctl_opacity[id], ds_ctl_hidden[id] ? 1 : 0,
            ds_ctl_turbo[id] ? 1 : 0, ds_ctl_hold[id] ? 1 : 0];
    }
    [s appendFormat:@"ui\tEDIT\t%.4f\t%.4f\n",
        ds_ui_haspos[0] ? ds_ui_fx[0] : -1, ds_ui_haspos[0] ? ds_ui_fy[0] : -1];
    [s appendFormat:@"ui\tHIDE\t%.4f\t%.4f\n",
        ds_ui_haspos[1] ? ds_ui_fx[1] : -1, ds_ui_haspos[1] ? ds_ui_fy[1] : -1];
    NSString *path = ds_layout_path(); NSError *err = nil;
    if (path && [s writeToFile:path atomically:YES
                      encoding:NSUTF8StringEncoding error:&err])
        LOG("[ds-edit] layout saved (%s) combos=%d all_hidden=%d",
            why, ds_combo_count(), ds_all_hidden);
    else
        LOG("[RED] [ds-edit] layout save failed (%s): %s", why,
            err ? err.localizedDescription.UTF8String : "no Documents");
}
// Combo text -> guest mask. Our labels or guest names, '+'-joined.
static BOOL ds_parse_combo(NSString *input, uint64_t *mask_out,
                           char *text_out, size_t cap, NSString **err_out) {
    static const char *names[] = { "ATK", "R", "ROLL", "A", "HEAVY", "ZR",
        "BLOCK", "L", "PARRY", "ZL", "USE", "B", "ITEM", "Y", "LOCK", "RS", "R3",
        "MENU", "PLUS", "MINUS", "-", "2H", "X", "L3", "LS",
        "UP", "DOWN", "LEFT", "RIGHT" };
    static const int bits[] = { B_R, B_R, B_A, B_A, B_ZR, B_ZR, B_L, B_L,
        B_ZL, B_ZL, B_B, B_B, B_Y, B_Y, B_RS, B_RS, B_RS, B_PLUS, B_PLUS,
        B_MINUS, B_MINUS, B_X, B_X, B_LS, B_LS, B_UP, B_DOWN, B_LEFT, B_RIGHT };
    NSArray<NSString *> *tok = [input.uppercaseString
        componentsSeparatedByString:@"+"];
    if (tok.count < 2 || tok.count > 6) {
        *err_out = @"Use 2 to 6 buttons joined with +, like L+R"; return NO;
    }
    uint64_t mask = 0; NSMutableArray<NSString *> *label = [NSMutableArray array];
    for (NSString *raw in tok) {
        NSString *t = [raw stringByTrimmingCharactersInSet:
            NSCharacterSet.whitespaceCharacterSet];
        int bit = -1;
        for (unsigned i = 0; i < sizeof names / sizeof *names; i++)
            if (!strcmp(t.UTF8String, names[i])) bit = bits[i];
        if (bit < 0) {
            *err_out = [NSString stringWithFormat:@"Unknown button: %@", t];
            return NO;
        }
        if (mask & (1ull << bit)) {
            *err_out = [NSString stringWithFormat:@"Repeated button: %@", t];
            return NO;
        }
        mask |= 1ull << bit; [label addObject:t];
    }
    NSString *joined = [label componentsJoinedByString:@"+"];
    if (joined.length >= cap || joined.length > 31) {
        *err_out = @"Combo name too long"; return NO;
    }
    snprintf(text_out, cap, "%s", joined.UTF8String);
    *mask_out = mask; return YES;
}

// Input counters read by the [ds] log line in the renderer (weak extern
// there, so non-iOS builds without DmGamepad still link).
volatile uint64_t dm_ds_input_samples, dm_ds_input_presses, dm_ds_cam_drags;
volatile uint64_t dm_ds_cam_moves, dm_ds_cam_lat_us_total, dm_ds_cam_lat_us_max;
volatile int32_t dm_ds_cam_rx_now, dm_ds_cam_ry_now;
volatile int64_t dm_ds_cam_drain_dx_milli, dm_ds_cam_drain_dy_milli;
volatile int32_t dm_ds_cam_rem_x_milli, dm_ds_cam_rem_y_milli;
// Drain timing (display-link frames): interval + jitter vs the link's
// own duration, zero-axis drains while a drag/pool was live (the old
// pulse-zero aliasing), stale-pool clears after a >250 ms stall.
// Printed by the periodic [ds-input] cam-drain line below; the [ds]
// renderer line can adopt these weak externs later.
volatile uint64_t dm_ds_cam_drain_n, dm_ds_cam_dt_us_total, dm_ds_cam_dt_us_max;
volatile uint64_t dm_ds_cam_jit_us_total, dm_ds_cam_jit_us_max;
volatile uint64_t dm_ds_cam_zero_n, dm_ds_cam_stale_n;

static CAShapeLayer *ds_key[DS_N], *ds_lab_bg;
static CATextLayer *ds_lab[DS_N];
static CAShapeLayer *ds_combo_key[DS_MAXCOMBO];
static CATextLayer *ds_combo_lab[DS_MAXCOMBO];
static UIButton *ds_edit_btn, *ds_hide_btn;
static UIView *ds_panel, *ds_panel_head, *ds_panel_content;
static UIScrollView *ds_panel_scroll;
static UILabel *ds_sel_label, *ds_combo_hint, *ds_combo_error, *ds_global_label, *ds_note_label;
static UILabel *ds_row_label[7], *ds_row_val[7], *ds_sw_label[3];
static UISlider *ds_row_slider[7];
static UISwitch *ds_sw[3];
static UIButton *ds_del_combo_btn, *ds_reset_all_btn;
static UITextField *ds_combo_field;
static BOOL ds_editing, ds_reset_armed;
static int ds_selected = -1, ds_drag_id = -1;
static __weak UITouch *ds_drag_touch;
static CGPoint ds_drag_offset, ds_drag_start;
static BOOL ds_drag_moved;   // past the 8pt threshold: only then move/save
static BOOL ds_latched[DS_MAXCTL], ds_prev_held[DS_MAXCTL], ds_held_now[DS_MAXCTL];
static uint64_t ds_latch_mask[DS_MAXCTL];
static double ds_turbo_start[DS_MAXCTL];
static CAShapeLayer *ds_ring, *ds_knob, *ds_dpad[4];
static BOOL ds_layers_ready;
static CGPoint ds_stick_origin, ds_stick_now, ds_cam_last;
static BOOL ds_stick_active, ds_cam_active;
static double ds_cam_pending_ts;   // oldest move not yet first-released
static double ds_cam_acc_x, ds_cam_acc_y;   // pt pool: deltas + remainder
static int32_t ds_cam_rx, ds_cam_ry;
static CADisplayLink *ds_cam_link;          // vsync drain (dsTick bootstraps)
static __weak id ds_cam_link_owner;         // pad instance the link targets
static double ds_cam_last_drain_ts;         // last display-frame drain time
static uint64_t ds_btn_bits, ds_dpad_bits;

- (BOOL)dsEnabled {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("DM_DS_TOUCH");
        on = e ? atoi(e) != 0
               : strcasecmp(DM_GAME_ID, "01004AB00A260000") == 0;
        if (on) LOG("front end: hard core 2 touch controls on "
                    "(ATK=R ROLL=A HEAVY=ZR BLOCK=L PARRY=ZL USE=B ITEM=Y "
                    "LOCK=RS MENU=Plus 2H=X; menus B confirm, A back; "
                    "DM_DS_TOUCH=0 restores the stock pad)");
    }
    return on;
}
- (BOOL)dsLogOn {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_DS_LOG"); on = !(e && !strcmp(e, "0")); }
    return on;
}
- (CGFloat)dsSens {   // editor camera slider; default DM_DS_CAM_SENS / 1.8
    ds_state_load_once();
    return ds_clampf(ds_g_cam_sens, 0.25f, 6);
}
- (CGFloat)dsCamK {
    // Axis gain: rx = clamp(K * SENS * sum dx_pt). K default 1800:
    // full stick at sum dx = 32767/(1800*1.8) = 10.1 pt per 60 Hz
    // tick = 606 pt/s drag at SENS 1.8 (assumption, BUILD-NOTES;
    // DS stick response is not in code, so Hamza tunes K/SENS).
    static CGFloat k = 0;
    if (!k) {
        const char *e = getenv("DM_DS_CAM_K");
        k = e && atof(e) > 0 ? (CGFloat)atof(e) : 1800;
        if (k < 10) k = 10; if (k > 20000) k = 20000;
        LOG("[ds-input] camera delta model K=%.1f SENS=%.3f full_at=%.2fpt/frame60 (DM_DS_CAM_K/DM_DS_CAM_SENS tune)",
            (double)k, (double)[self dsSens], 32767.0 / (k * [self dsSens]));
    }
    return k;
}
- (UIButton *)dsMakePill:(NSString *)title action:(SEL)action {
    UIButton *b = [UIButton buttonWithType:UIButtonTypeCustom];
    [b setTitle:title forState:UIControlStateNormal];
    [b setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    b.titleLabel.font = [UIFont boldSystemFontOfSize:12];
    b.backgroundColor = [UIColor colorWithWhite:0 alpha:0.45];
    b.layer.cornerRadius = 16; b.layer.borderWidth = 1;
    b.layer.borderColor = [UIColor colorWithWhite:1 alpha:0.35].CGColor;
    b.accessibilityLabel = title;
    [b addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    [self addSubview:b];
    return b;
}
- (void)dsEnsureLayers {
    ds_state_load_once();
    if (ds_layers_ready) return;
    ds_layers_ready = YES;
    ds_ring = shape(_controls); ds_ring.fillColor = k_ringFill.CGColor;
    ds_knob = shape(_controls);
    for (int i = 0; i < DS_N; i++) {
        ds_key[i] = shape(_controls);
        ds_lab[i] = label(ds_key[i], ds_name[i]);
    }
    for (int i = 0; i < 4; i++) ds_dpad[i] = shape(_controls);
    for (int i = 0; i < DS_MAXCOMBO; i++) {
        ds_combo_key[i] = shape(_controls);
        ds_combo_lab[i] = label(ds_combo_key[i], @"");
        ds_combo_key[i].hidden = YES;
    }
    ds_edit_btn = [self dsMakePill:@"EDIT" action:@selector(dsEditTapped)];
    ds_hide_btn = [self dsMakePill:@"HIDE" action:@selector(dsHideTapped)];
}
// Geometry in points. u matches the stock pad's unit (430 pt tall = 1).
- (CGPoint)dsCenter:(int)i {
    if (ds_ctl_haspos[i] && self.bounds.size.width > 0)
        return CGPointMake(ds_ctl_fx[i] * self.bounds.size.width,
                           ds_ctl_fy[i] * self.bounds.size.height);
    CGRect s = self.corner; CGFloat u = self.u;
    CGFloat L = CGRectGetMinX(s), R = CGRectGetMaxX(s);
    CGFloat T = CGRectGetMinY(self.safe), B = CGRectGetMaxY(s);
    switch (i) {
        case DS_ROLL:  return CGPointMake(R - 72 * u, B - 72 * u);
        case DS_ATK:   return CGPointMake(R - 156 * u, B - 64 * u);
        case DS_HEAVY: return CGPointMake(R - 80 * u, B - 158 * u);
        case DS_USE:   return CGPointMake(R - 164 * u, B - 148 * u);
        case DS_ITEM:  return CGPointMake(R - 242 * u, B - 72 * u);
        case DS_LOCK:  return CGPointMake(R - 242 * u, B - 152 * u);
        case DS_BLOCK: return CGPointMake(L + 64 * u, B - 158 * u);
        case DS_PARRY: return CGPointMake(L + 64 * u, B - 238 * u);
        case DS_MENU:  return CGPointMake(R - 54 * u, T + 40 * u);
        case DS_MINUS: return CGPointMake(L + 54 * u, T + 40 * u);
        case DS_L3:    return CGPointMake(L + 122 * u, T + 40 * u);
        default:       return CGPointMake(L + 190 * u, T + 40 * u);   // 2H
    }
}
- (CGFloat)dsRadius:(int)i {
    CGFloat u = self.u * ds_ctl_scale[i] * ds_g_scale;
    switch (i) {
        case DS_ROLL: return 36 * u;
        case DS_ATK: return 34 * u;
        case DS_HEAVY: case DS_BLOCK: return 31 * u;
        case DS_USE: case DS_PARRY: return 29 * u;
        case DS_ITEM: case DS_LOCK: return 27 * u;
        case DS_MENU: return 25 * u;
        default: return 20 * u;   // minus / L3 / 2H
    }
}
- (CGPoint)dsDpadCenter {
    if (ds_ctl_haspos[DS_DPAD_ID] && self.bounds.size.width > 0)
        return CGPointMake(ds_ctl_fx[DS_DPAD_ID] * self.bounds.size.width,
                           ds_ctl_fy[DS_DPAD_ID] * self.bounds.size.height);
    CGRect s = self.corner; CGFloat u = self.u;
    return CGPointMake(CGRectGetMinX(s) + 158 * u, CGRectGetMaxY(s) - 222 * u);
}
- (CGFloat)dsDpadR { return 36 * self.u * ds_ctl_scale[DS_DPAD_ID] * ds_g_scale; }
- (CGPoint)dsStickHome {
    if (ds_ctl_haspos[DS_STICK_ID] && self.bounds.size.width > 0)
        return CGPointMake(ds_ctl_fx[DS_STICK_ID] * self.bounds.size.width,
                           ds_ctl_fy[DS_STICK_ID] * self.bounds.size.height);
    CGRect s = self.corner; CGFloat u = self.u;
    return CGPointMake(CGRectGetMinX(s) + 96 * u, CGRectGetMaxY(s) - 78 * u);
}
- (CGFloat)dsStickR { return 54 * self.u * ds_ctl_scale[DS_STICK_ID] * ds_g_scale; }
- (CGPoint)dsComboCenter:(int)slot {
    int id = DS_COMBO0 + slot;
    if (ds_ctl_haspos[id] && self.bounds.size.width > 0)
        return CGPointMake(ds_ctl_fx[id] * self.bounds.size.width,
                           ds_ctl_fy[id] * self.bounds.size.height);
    CGFloat u = self.u;   // cascade near the middle, clear of the thumbs
    return CGPointMake(self.bounds.size.width * 0.5 + (slot % 4 - 1.5) * 84 * u,
                       self.bounds.size.height * 0.40 + (slot / 4) * 78 * u);
}
- (CGFloat)dsComboR:(int)slot {
    return 30 * self.u * ds_ctl_scale[DS_COMBO0 + slot] * ds_g_scale;
}
- (CGPoint)dsCtlCenter:(int)id {
    if (id == DS_STICK_ID) return [self dsStickHome];
    if (id == DS_DPAD_ID) return [self dsDpadCenter];
    if (id >= DS_COMBO0) return [self dsComboCenter:id - DS_COMBO0];
    return [self dsCenter:id];
}
- (CGFloat)dsCtlRadius:(int)id {
    if (id == DS_STICK_ID) return [self dsStickR];
    if (id == DS_DPAD_ID) return [self dsDpadR];
    if (id >= DS_COMBO0) return [self dsComboR:id - DS_COMBO0];
    return [self dsRadius:id];
}
- (NSString *)dsCtlName:(int)id {
    if (id == DS_STICK_ID) return @"STICK";
    if (id == DS_DPAD_ID) return @"D-PAD";
    if (id >= DS_COMBO0) return @(ds_combo_text[id - DS_COMBO0]);
    return ds_name[id];
}
- (uint64_t)dsCtlMask:(int)id {
    if (id >= DS_COMBO0) return ds_combo_mask[id - DS_COMBO0];
    if (id < DS_N) return 1ull << ds_bit[id];
    return 0;
}
// SETTINGS pill rect (front_ios.m overlay): top-centre, 118x34u at
// safe-top + 10u, above the pad. EDIT/HIDE dragged (or loaded) under
// it are untappable -- the v15 trap. Clamp pill centres out of that
// rect and keep the two pills separated, on drag and on load.
- (CGRect)dsSettingsRect {
    CGRect b = self.bounds;
    CGRect safe = UIEdgeInsetsInsetRect(b, self.safeAreaInsets);
    CGFloat u = fmin(b.size.height / 430.0, 1.3);
    CGFloat w = 118 * u, h = 34 * u;
    return CGRectMake(floor(CGRectGetMidX(b) - w / 2),
                      floor(CGRectGetMinY(safe) + 10 * u), w, h);
}
- (CGPoint)dsPillDefaultCenter:(int)which {
    CGRect s = self.corner; CGFloat u = self.u;
    return CGPointMake(CGRectGetMaxX(s) - (which ? 138 : 214) * u,
                       CGRectGetMinY(self.safe) + 40 * u);
}
- (CGPoint)dsPillRawCenter:(int)which {
    if (ds_ui_haspos[which] && self.bounds.size.width > 0)
        return CGPointMake(ds_ui_fx[which] * self.bounds.size.width,
                           ds_ui_fy[which] * self.bounds.size.height);
    return [self dsPillDefaultCenter:which];
}
- (CGPoint)dsPillClampCenter:(int)which center:(CGPoint)c {
    CGFloat u = self.u, w = 68 * u, h = 32 * u;
    CGRect b = self.bounds;
    if (b.size.width < w + 8 || b.size.height < h + 8)
        return [self dsPillDefaultCenter:which];   // fallback entry
    for (int iter = 0; iter < 4; iter++) {
        c.x = ds_clampf(c.x, w / 2 + 4, b.size.width - w / 2 - 4);
        c.y = ds_clampf(c.y, h / 2 + 4, b.size.height - h / 2 - 4);
        CGRect mine = CGRectMake(c.x - w / 2, c.y - h / 2, w, h);
        CGRect set = CGRectInset([self dsSettingsRect], -6, -6);
        if (CGRectIntersectsRect(mine, set)) {
            // Push out along the cheapest side that stays in bounds.
            CGFloat left = CGRectGetMinX(set) - w / 2 - 2;
            CGFloat right = CGRectGetMaxX(set) + w / 2 + 2;
            CGFloat below = CGRectGetMaxY(set) + h / 2 + 2;
            CGFloat dl = fabs(c.x - left), dr = fabs(c.x - right);
            CGFloat db = fabs(c.y - below);
            if (db <= dl && db <= dr) c.y = below;
            else if (dl <= dr) c.x = left;
            else c.x = right;
            continue;
        }
        CGPoint other = [self dsPillRawCenter:1 - which];
        CGRect theirs = CGRectMake(other.x - w / 2 - 4, other.y - h / 2 - 4,
                                   w + 8, h + 8);
        if (CGRectIntersectsRect(mine, theirs)) {
            CGFloat px = (w + 8) - fabs(c.x - other.x);
            CGFloat py = (h + 8) - fabs(c.y - other.y);
            if (px < py) c.x += (c.x >= other.x ? px : -px);
            else c.y += (c.y >= other.y ? py : -py);
            continue;
        }
        break;
    }
    c.x = ds_clampf(c.x, w / 2 + 4, b.size.width - w / 2 - 4);
    c.y = ds_clampf(c.y, h / 2 + 4, b.size.height - h / 2 - 4);
    CGRect mine = CGRectMake(c.x - w / 2, c.y - h / 2, w, h);
    if (CGRectIntersectsRect(mine, CGRectInset([self dsSettingsRect], -6, -6)))
        return [self dsPillDefaultCenter:which];   // fallback entry
    return c;
}
- (CGRect)dsPillFrame:(int)which {   // 0 EDIT, 1 HIDE: top row, left of MENU
    CGFloat u = self.u, w = 68 * u, h = 32 * u;
    CGPoint c = [self dsPillClampCenter:which
                                 center:[self dsPillRawCenter:which]];
    return CGRectMake(c.x - w / 2, c.y - h / 2, w, h);
}
static CGPathRef dsCircle(CGPoint c, CGFloat r) {
    return CGPathCreateWithEllipseInRect(CGRectMake(c.x - r, c.y - r, 2 * r, 2 * r), NULL);
}
- (void)dsPlaceLabel:(CATextLayer *)t center:(CGPoint)c size:(CGFloat)fs {
    [self dsPlaceLabel:t center:c size:fs width:fs * 4.2];
}
- (void)dsPlaceLabel:(CATextLayer *)t center:(CGPoint)c size:(CGFloat)fs width:(CGFloat)w {
    CTFontRef f = CTFontCreateUIFontForLanguage(kCTFontUIFontEmphasizedSystem, fs, NULL);
    t.font = f; t.fontSize = fs;
    CGFloat h = CTFontGetAscent(f) + CTFontGetDescent(f) + CTFontGetLeading(f);
    t.frame = CGRectMake(c.x - w / 2, c.y - h / 2, w, h);
    CFRelease(f);
}
- (void)dsLayout {
    UIWindowScene *ws = self.window.windowScene;
    if (ws) atomic_store(&g_iface_orient, (int)ws.effectiveGeometry.interfaceOrientation);
    [self dsEnsureLayers];
    CGFloat u = self.u;
    [CATransaction begin]; [CATransaction setDisableActions:YES];
    _controls.frame = self.layer.bounds;
    for (int i = 0; i < DS_N; i++) {
        CGPoint c = [self dsCenter:i]; CGFloat r = [self dsRadius:i];
        CGPathRef p = dsCircle(c, r);
        ds_key[i].path = p; ds_key[i].shadowPath = p; CGPathRelease(p);
        CGFloat f = ds_clampf(ds_ctl_scale[i] * ds_g_scale, 0.7f, 1.6f);
        [self dsPlaceLabel:ds_lab[i] center:c
                      size:(r / (ds_ctl_scale[i] * ds_g_scale) > 28 * u ? 15 : 12) * u * f];
    }
    for (int i = 0; i < DS_MAXCOMBO; i++) {
        if (!ds_combo_used[i]) { ds_combo_key[i].hidden = YES; continue; }
        CGPoint c = [self dsComboCenter:i]; CGFloat r = [self dsComboR:i];
        CGPathRef p = dsCircle(c, r);
        ds_combo_key[i].path = p; ds_combo_key[i].shadowPath = p; CGPathRelease(p);
        ds_combo_lab[i].string = @(ds_combo_text[i]);
        CGFloat f = ds_clampf(ds_ctl_scale[DS_COMBO0 + i] * ds_g_scale, 0.7f, 1.6f);
        NSUInteger len = strlen(ds_combo_text[i]);
        CGFloat fs = 13 * u * f * (len > 7 ? 7.0 / len : 1);
        [self dsPlaceLabel:ds_combo_lab[i] center:c size:fs width:r * 1.9];
    }
    // Small D-pad: four arm wedges around its centre.
    CGPoint dc = [self dsDpadCenter]; CGFloat dr = [self dsDpadR];
    static const CGFloat dx_[4] = {0, 1, 0, -1}, dy_[4] = {-1, 0, 1, 0};
    for (int i = 0; i < 4; i++) {
        CGPoint c = CGPointMake(dc.x + dx_[i] * dr * 0.62, dc.y + dy_[i] * dr * 0.62);
        CGPathRef p = dsCircle(c, dr * 0.42);
        ds_dpad[i].path = p; ds_dpad[i].shadowPath = p; CGPathRelease(p);
    }
    CGPoint home = ds_stick_active ? ds_stick_origin : [self dsStickHome];
    CGPathRef rp = dsCircle(home, [self dsStickR]);
    ds_ring.path = rp; ds_ring.shadowPath = rp; CGPathRelease(rp);
    CGFloat k = 26 * u * ds_clampf(ds_ctl_scale[DS_STICK_ID] * ds_g_scale, 0.6f, 1.8f);
    ds_knob.bounds = CGRectMake(0, 0, 2 * k, 2 * k);
    CGPathRef kp = dsCircle(CGPointMake(k, k), k);
    ds_knob.path = kp; ds_knob.shadowPath = kp; CGPathRelease(kp);
    [CATransaction commit];
    if (ds_edit_btn) {
        // Load nudge: a persisted pill trapped under SETTINGS (or on
        // the other pill) is moved to its clamped spot and re-saved,
        // so the trap cannot survive a relaunch.
        for (int k = 0; k < 2; k++) if (ds_ui_haspos[k] &&
            self.bounds.size.width > 0 && self.bounds.size.height > 0) {
            CGPoint raw = [self dsPillRawCenter:k];
            CGPoint cl = [self dsPillClampCenter:k center:raw];
            if (hypot(cl.x - raw.x, cl.y - raw.y) > 0.5) {
                ds_ui_fx[k] = cl.x / self.bounds.size.width;
                ds_ui_fy[k] = cl.y / self.bounds.size.height;
                LOG("[ds-edit] pill %s nudged out of SETTINGS/overlap trap",
                    k ? "HIDE" : "EDIT");
                ds_state_save("pill nudge");
            }
        }
        ds_edit_btn.frame = [self dsPillFrame:0];
        ds_hide_btn.frame = [self dsPillFrame:1];
        ds_edit_btn.titleLabel.font = [UIFont boldSystemFontOfSize:12 * u];
        ds_hide_btn.titleLabel.font = [UIFont boldSystemFontOfSize:12 * u];
        ds_edit_btn.layer.cornerRadius = ds_hide_btn.layer.cornerRadius = 16 * u;
        [ds_hide_btn setTitle:ds_all_hidden ? @"SHOW" : @"HIDE"
                     forState:UIControlStateNormal];
        ds_edit_btn.hidden = _padOff || (ds_all_hidden && !ds_editing);
        ds_hide_btn.hidden = _padOff;
        ds_edit_btn.alpha = ds_editing ? 0.85 : 0.95;
        ds_hide_btn.alpha = ds_all_hidden && !ds_editing ? 0.35 : 0.95;
        // In edit mode the pad drags the pills; taps work only outside it.
        ds_edit_btn.userInteractionEnabled = !ds_editing;
        ds_hide_btn.userInteractionEnabled = !ds_editing;
        [self bringSubviewToFront:ds_edit_btn];
        [self bringSubviewToFront:ds_hide_btn];
    }
    if (ds_panel) {
        ds_panel.hidden = !ds_editing || _padOff;
        if (!ds_panel.hidden) {
            CGRect b = self.bounds, f = ds_panel.frame;
            f.size.width = fmin(330, b.size.width - 16);
            f.size.height = fmin(430, b.size.height - 16);
            f.origin.x = ds_clampf(f.origin.x, 4, fmax(4, b.size.width - f.size.width - 4));
            f.origin.y = ds_clampf(f.origin.y, 4, fmax(4, b.size.height - f.size.height - 4));
            ds_panel.frame = f;
            [self dsPanelLayout];
        }
        [self bringSubviewToFront:ds_panel];
    }
    [self dsRefresh];
}
- (void)dsStyle:(CAShapeLayer *)l ctl:(int)id on:(BOOL)on idle:(UIColor *)idle {
    BOOL ghost = ds_editing && (ds_ctl_hidden[id] || ds_all_hidden);
    l.hidden = !ds_editing && (ds_all_hidden || ds_ctl_hidden[id]);
    l.opacity = ghost ? 0.3f
                      : ds_clampf(ds_g_opacity * ds_ctl_opacity[id], 0.05f, 1);
    l.fillColor = (on ? k_on : idle).CGColor;
    BOOL sel = ds_editing && ds_selected == id;
    l.strokeColor = (sel ? UIColor.yellowColor : k_line).CGColor;
    l.lineWidth = sel ? 3 : 1.5;
    if (ghost) l.lineDashPattern = @[@4, @4]; else l.lineDashPattern = nil;
}
- (void)dsRefresh {
    if (!ds_layers_ready) return;
    [CATransaction begin]; [CATransaction setDisableActions:YES];
    for (int i = 0; i < DS_N; i++) {
        BOOL on = (ds_btn_bits >> ds_bit[i]) & 1;
        [self dsStyle:ds_key[i] ctl:i on:on idle:k_idle];
        ds_lab[i].foregroundColor = (on ? k_textOn : k_text).CGColor;
    }
    for (int i = 0; i < DS_MAXCOMBO; i++) {
        if (!ds_combo_used[i]) { ds_combo_key[i].hidden = YES; continue; }
        uint64_t m = ds_combo_mask[i];
        BOOL on = m && ((ds_btn_bits | ds_dpad_bits) & m) == m;
        [self dsStyle:ds_combo_key[i] ctl:DS_COMBO0 + i on:on idle:k_idle];
        ds_combo_lab[i].foregroundColor = (on ? k_textOn : k_text).CGColor;
    }
    static const int db[4] = {B_UP, B_RIGHT, B_DOWN, B_LEFT};
    for (int i = 0; i < 4; i++) {
        BOOL on = (ds_dpad_bits >> db[i]) & 1;
        [self dsStyle:ds_dpad[i] ctl:DS_DPAD_ID on:on idle:k_idle];
    }
    CGPoint home = ds_stick_active ? ds_stick_origin : [self dsStickHome];
    CGPoint o = CGPointZero;
    if (ds_stick_active) {
        o = CGPointMake(ds_stick_now.x - home.x, ds_stick_now.y - home.y);
        CGFloat d = hypot(o.x, o.y), R = [self dsStickR];
        if (d > R) { o.x *= R / d; o.y *= R / d; }
    }
    ds_knob.position = CGPointMake(home.x + o.x, home.y + o.y);
    [self dsStyle:ds_ring ctl:DS_STICK_ID on:NO idle:k_ringFill];
    [self dsStyle:ds_knob ctl:DS_STICK_ID on:ds_stick_active idle:k_idle];
    [CATransaction commit];
}
- (void)dsApplyLayout {
    [self dsEnsureLayers];
    [CATransaction begin]; [CATransaction setDisableActions:YES];
    for (int b = 0; b < B_N; b++) _key[b].hidden = YES;
    _ring.hidden = _knob.hidden = _swap.hidden = YES;
    _run.hidden = _aim.hidden = _throw.hidden = YES;
    _gas.hidden = _brake.hidden = YES;
    [CATransaction commit];
    [self dsLayout];   // visibility/opacity from editor state
    [self setNeedsLayout];
}
- (int)dsButtonAt:(CGPoint)p {   // control id: button or combo
    ds_state_load_once();
    if (ds_all_hidden || ds_editing) return -1;
    int best = -1; CGFloat bd = 1e9;
    for (int i = 0; i < DS_N; i++) {
        if (ds_ctl_hidden[i]) continue;
        CGFloat d = dist(p, [self dsCenter:i]) / ([self dsRadius:i] * 1.3);
        if (d <= 1 && d < bd) { bd = d; best = i; }
    }
    for (int i = 0; i < DS_MAXCOMBO; i++) {
        if (!ds_combo_used[i] || ds_ctl_hidden[DS_COMBO0 + i]) continue;
        CGFloat d = dist(p, [self dsComboCenter:i]) / ([self dsComboR:i] * 1.3);
        if (d <= 1 && d < bd) { bd = d; best = DS_COMBO0 + i; }
    }
    return best;
}
- (int)dsEditHitAt:(CGPoint)p {   // edit mode: pills, then any control (ghosts too)
    if (CGRectContainsPoint(CGRectInset([self dsPillFrame:0], -6, -6), p))
        return DS_EDIT_ID;
    if (CGRectContainsPoint(CGRectInset([self dsPillFrame:1], -6, -6), p))
        return DS_HIDE_ID;
    int best = -1; CGFloat bd = 1e9;
    for (int id = 0; id < DS_MAXCTL; id++) {
        if (id >= DS_COMBO0 && !ds_combo_used[id - DS_COMBO0]) continue;
        CGFloat d = dist(p, [self dsCtlCenter:id]) / ([self dsCtlRadius:id] * 1.25);
        if (d <= 1 && d < bd) { bd = d; best = id; }
    }
    return best;
}
- (uint64_t)dsDpadAt:(CGPoint)p {
    CGPoint c = [self dsDpadCenter];
    CGFloat dx = p.x - c.x, dy = p.y - c.y;
    if (hypot(dx, dy) < [self dsDpadR] * 0.25) return 0;
    double a = atan2(-dy, dx) * 180 / M_PI; uint64_t m = 0;
    if (a > -67.5 && a < 67.5) m |= 1ull << B_RIGHT;
    if (a > 22.5 && a < 157.5) m |= 1ull << B_UP;
    if (a > 112.5 || a < -112.5) m |= 1ull << B_LEFT;
    if (a < -22.5 && a > -157.5) m |= 1ull << B_DOWN;
    return m;
}
- (void)dsInputLog:(const char *)what {
    if (![self dsLogOn]) return;
    static int n;
    if (n++ < 300) LOG("[ds-input] %s btn=%#llx dpad=%#llx stick=%d cam=%d",
        what, (unsigned long long)ds_btn_bits, (unsigned long long)ds_dpad_bits,
        ds_stick_active, ds_cam_active);
}
- (void)dsPublishZero {
    ds_btn_bits = ds_dpad_bits = 0;
    dm_ds_cam_rx_now = dm_ds_cam_ry_now = 0;
    pthread_mutex_lock(&g_mu);
    g_touch_face = g_touch_btn = 0;
    g_touch_lx = g_touch_ly = g_touch_rx = g_touch_ry = 0;
    pthread_mutex_unlock(&g_mu);
    publish();
    [self dsRefresh];
}
- (void)dsRecompute {
    ds_state_load_once();
    if (ds_editing) {   // no game input fires while editing
        ds_cam_rx = ds_cam_ry = 0;
        [self dsPublishZero];
        return;
    }
    uint64_t raw[DS_MAXCTL] = {0};
    BOOL held[DS_MAXCTL] = {0};
    for (UITouch *t in _owner) {
        uint64_t v = [_owner objectForKey:t].unsignedLongLongValue;
        int c = (int)(v & 0xff);
        if (c == DS_C_BTN) {
            int id = (int)(v >> 8);
            if (id < DS_MAXCTL) { held[id] = YES; raw[id] |= [self dsCtlMask:id]; }
        } else if (c == DS_C_DPAD) {
            held[DS_DPAD_ID] = YES;
            raw[DS_DPAD_ID] |= [self dsDpadAt:[t locationInView:self]];
        }
    }
    // HOLD: press edge toggles the latch; bits stay on until pressed
    // again. TURBO: bits pulse at ds_g_turbo_hz (50% duty from the
    // press/latch moment; dsTick recomputes at 60 Hz while active).
    const uint64_t dpad_all = (1ull << B_UP) | (1ull << B_DOWN) |
                              (1ull << B_LEFT) | (1ull << B_RIGHT);
    uint64_t btn = 0, dpad = 0;
    double now = CACurrentMediaTime();
    for (int id = 0; id < DS_MAXCTL; id++) {
        if (id == DS_STICK_ID) continue;
        if (id >= DS_COMBO0 && !ds_combo_used[id - DS_COMBO0]) {
            ds_latched[id] = ds_prev_held[id] = ds_held_now[id] = NO;
            continue;
        }
        BOOL edge = held[id] && !ds_prev_held[id];
        uint64_t bits;
        if (ds_ctl_hold[id]) {
            if (edge) {
                ds_latched[id] = !ds_latched[id];
                if (ds_latched[id]) {
                    ds_latch_mask[id] = raw[id]; ds_turbo_start[id] = now;
                }
            } else if (ds_latched[id] && held[id] && raw[id])
                ds_latch_mask[id] = raw[id];   // D-pad direction follows
            bits = ds_latched[id] ? ds_latch_mask[id] : 0;
        } else {
            ds_latched[id] = NO;
            if (edge) ds_turbo_start[id] = now;
            bits = raw[id];
        }
        if (bits && ds_ctl_turbo[id] &&
            fmod((now - ds_turbo_start[id]) * ds_g_turbo_hz, 1.0) >= 0.5)
            bits = 0;
        btn |= bits & ~dpad_all; dpad |= bits & dpad_all;
        ds_prev_held[id] = held[id]; ds_held_now[id] = held[id];
    }
    uint64_t pressed = btn & ~ds_btn_bits;
    if (pressed) {
        dm_ds_input_presses += __builtin_popcountll(pressed);
        for (int i = 0; i < DS_N; i++)
            if (pressed & (1ull << ds_bit[i])) {
                char buf[64]; snprintf(buf, sizeof buf, "press %s", ds_name[i].UTF8String);
                ds_btn_bits = btn; [self dsInputLog:buf];
            }
    }
    ds_btn_bits = btn; ds_dpad_bits = dpad;
    int32_t lx = 0, ly = 0;
    if (ds_stick_active) {
        CGFloat dx = ds_stick_now.x - ds_stick_origin.x;
        CGFloat dy = ds_stick_now.y - ds_stick_origin.y;
        CGFloat R = [self dsStickR], d = hypot(dx, dy), dz = R * 0.12;
        if (d > dz) {
            CGFloat m = fmin(fmin((d - dz) / (R - dz), 1) * ds_g_stick_sens, 1) / d;
            lx = (int32_t)lrint(dx * m * 32767);
            ly = (int32_t)lrint(-dy * m * 32767);
        }
    }
    // Camera axis is owned by the display-link drain (above);
    // dsRecompute only republishes the current drained sample beside
    // stick/buttons, it never recomputes or extends it.
    dm_ds_cam_rx_now = ds_cam_rx;
    dm_ds_cam_ry_now = ds_cam_ry;
    dm_ds_input_samples++;
    pthread_mutex_lock(&g_mu);
    g_touch_face = btn & 0xf; g_touch_btn = dpad | (btn & ~0xfull);
    g_touch_lx = lx; g_touch_ly = ly;
    g_touch_rx = ds_cam_rx;
    g_touch_ry = ds_cam_ry;
    pthread_mutex_unlock(&g_mu);
    publish();
    [self dsRefresh];
}
- (void)dsCamDrainAt:(double)now duration:(double)dur {
    // One display frame of the fractional drain (see header): release
    // dt/H of the pt pool as a held velocity level, H = 2 frames:
    // axis = gain * pool / (60*H): dt cancels, so timer/display
    // jitter changes neither speed nor total delta; the guest
    // integrating axis*its_dt recovers the finger's pt at any fps.
    if (![self dsEnabled]) return;
    if (_padOff || ds_editing) {   // never leave a held level spinning
        if (ds_editing) { ds_cam_acc_x = ds_cam_acc_y = 0; ds_cam_pending_ts = 0; }
        if (ds_cam_rx || ds_cam_ry) { ds_cam_rx = ds_cam_ry = 0; [self dsRecompute]; }
        ds_cam_last_drain_ts = now;
        return;
    }
    if (dur <= 0 || dur > 0.05) dur = 1.0 / 60;
    double raw_dt = ds_cam_last_drain_ts ? now - ds_cam_last_drain_ts : dur;
    if (raw_dt < 0) raw_dt = dur;
    ds_cam_last_drain_ts = now;
    if (raw_dt > 0.25) {   // stall/background: stale pool must not spin
        ds_cam_acc_x = ds_cam_acc_y = 0; ds_cam_pending_ts = 0;
        dm_ds_cam_rem_x_milli = dm_ds_cam_rem_y_milli = 0;
        dm_ds_cam_stale_n++;
        if (ds_cam_rx || ds_cam_ry) { ds_cam_rx = ds_cam_ry = 0; [self dsRecompute]; }
        return;
    }
    double dt = fmin(fmax(raw_dt, 0.004), 0.05);
    dm_ds_cam_drain_n++;
    uint64_t dt_us = (uint64_t)(raw_dt * 1e6), jit_us = (uint64_t)(fabs(raw_dt - dur) * 1e6);
    dm_ds_cam_dt_us_total += dt_us;
    if (dt_us > dm_ds_cam_dt_us_max) dm_ds_cam_dt_us_max = dt_us;
    dm_ds_cam_jit_us_total += jit_us;
    if (jit_us > dm_ds_cam_jit_us_max) dm_ds_cam_jit_us_max = jit_us;
    CGFloat gain = [self dsCamK] * [self dsSens];
    double horizon = 2.0 * dur;
    double want_x = gain * ds_cam_acc_x / (60 * horizon);
    double want_y = -gain * ds_cam_acc_y / (60 * horizon);
    int32_t rx = (int32_t)lrint(fmax(-32767, fmin(32767, want_x)));
    int32_t ry = (int32_t)lrint(fmax(-32767, fmin(32767, want_y)));
    // pt this frame's level accounts for; capped at the pool so a
    // long frame cannot overshoot/flip it, saturated excess (rx
    // clamped) simply stays queued for later frames.
    double used_x = rx * 60 * dt / gain, used_y = -ry * 60 * dt / gain;
    if (fabs(used_x) > fabs(ds_cam_acc_x)) used_x = ds_cam_acc_x;
    if (fabs(used_y) > fabs(ds_cam_acc_y)) used_y = ds_cam_acc_y;
    dm_ds_cam_drain_dx_milli += (int64_t)lrint(used_x * 1000);
    dm_ds_cam_drain_dy_milli += (int64_t)lrint(used_y * 1000);
    ds_cam_acc_x -= used_x; ds_cam_acc_y -= used_y;
    if (fabs(ds_cam_acc_x) < 0.001) ds_cam_acc_x = 0;   // <0.001pt: frozen exactly
    if (fabs(ds_cam_acc_y) < 0.001) ds_cam_acc_y = 0;
    dm_ds_cam_rem_x_milli = (int32_t)lrint(ds_cam_acc_x * 1000);
    dm_ds_cam_rem_y_milli = (int32_t)lrint(ds_cam_acc_y * 1000);
    if (!rx && !ry && (ds_cam_active || ds_cam_acc_x || ds_cam_acc_y))
        dm_ds_cam_zero_n++;   // pulse-zero aliasing counter (want ~0 mid-drag)
    if ((rx || ry) && ds_cam_pending_ts > 0) {
        double lat = now - ds_cam_pending_ts;   // move -> first release
        if (lat >= 0 && lat < 1) {
            uint64_t us = (uint64_t)(lat * 1e6);
            dm_ds_cam_moves++;
            dm_ds_cam_lat_us_total += us;
            if (us > dm_ds_cam_lat_us_max) dm_ds_cam_lat_us_max = us;
        }
        ds_cam_pending_ts = 0;
    }
    if (!ds_cam_acc_x && !ds_cam_acc_y) ds_cam_pending_ts = 0;
    static uint64_t log_n, log_live;
    if (rx || ry) log_live++;
    if (++log_n >= 300) {   // ~5 s: drain timing proof, only if camera used
        if (log_live && [self dsLogOn] && dm_ds_cam_drain_n)
            LOG("[ds-input] cam-drain n=%llu dt_avg=%.2fms dt_max=%.2fms jit_avg=%.2fms jit_max=%.2fms zero=%llu stale=%llu rx=%d ry=%d pool=%.2f,%.2fpt",
                (unsigned long long)dm_ds_cam_drain_n,
                dm_ds_cam_dt_us_total / 1000.0 / dm_ds_cam_drain_n,
                dm_ds_cam_dt_us_max / 1000.0,
                dm_ds_cam_jit_us_total / 1000.0 / dm_ds_cam_drain_n,
                dm_ds_cam_jit_us_max / 1000.0,
                (unsigned long long)dm_ds_cam_zero_n,
                (unsigned long long)dm_ds_cam_stale_n, rx, ry,
                ds_cam_acc_x, ds_cam_acc_y);
        log_n = log_live = 0;
    }
    if (rx == ds_cam_rx && ry == ds_cam_ry) return;   // level already published
    ds_cam_rx = rx; ds_cam_ry = ry;
    [self dsRecompute];
}
- (void)dsCamFrame:(CADisplayLink *)link {
    [self dsCamDrainAt:link.timestamp duration:link.duration];
}
- (void)dsTick {
    // Heartbeat from the stock 60 Hz run-loop timer (overlay hook):
    // bootstrap/own the CADisplayLink drain, never drain here while
    // it lives (that was the aliasing source). Fallback drain only
    // if no link could be created.
    if (![self dsEnabled]) return;
    if (!ds_editing && !_padOff)   // turbo square wave at the 60 Hz tick
        for (int id = 0; id < DS_MAXCTL; id++)
            if (ds_ctl_turbo[id] && (ds_held_now[id] || ds_latched[id])) {
                [self dsRecompute]; break;
            }
    if (ds_cam_link && ds_cam_link_owner != self) {
        [ds_cam_link invalidate]; ds_cam_link = nil;   // pad was recreated
    }
    if (!ds_cam_link) {
        ds_cam_link = [CADisplayLink displayLinkWithTarget:self
                                                  selector:@selector(dsCamFrame:)];
        if (ds_cam_link) {
            ds_cam_link_owner = self;
            if (@available(iOS 15.0, *))
                ds_cam_link.preferredFrameRateRange = CAFrameRateRangeMake(60, 60, 60);
            else
                ds_cam_link.preferredFramesPerSecond = 60;
            [ds_cam_link addToRunLoop:NSRunLoop.mainRunLoop
                              forMode:NSRunLoopCommonModes];
            ds_cam_last_drain_ts = 0;
            LOG("[ds-input] camera drain on CADisplayLink (vsync, fractional velocity level)");
        }
    }
    if (!ds_cam_link) { [self dsCamDrainAt:CACurrentMediaTime() duration:1.0 / 60]; return; }
    if (ds_cam_link.paused && !_padOff) ds_cam_link.paused = NO;
    // Watchdog: link stopped (window gone) but timer still runs and a
    // level is held -> zero it rather than spin the guest camera.
    if ((ds_cam_rx || ds_cam_ry) && ds_cam_last_drain_ts &&
        CACurrentMediaTime() - ds_cam_last_drain_ts > 0.25) {
        ds_cam_acc_x = ds_cam_acc_y = 0; ds_cam_pending_ts = 0;
        dm_ds_cam_rem_x_milli = dm_ds_cam_rem_y_milli = 0;
        dm_ds_cam_stale_n++;
        ds_cam_rx = ds_cam_ry = 0;
        [self dsRecompute];
    }
}
- (void)dsResetState {
    ds_stick_active = ds_cam_active = NO;
    ds_cam_rx = ds_cam_ry = 0;
    ds_cam_acc_x = ds_cam_acc_y = 0; ds_cam_pending_ts = 0;
    ds_cam_last_drain_ts = 0;
    if (ds_cam_link_owner == self) ds_cam_link.paused = YES;   // dsTick resumes
    dm_ds_cam_rem_x_milli = dm_ds_cam_rem_y_milli = 0;
    ds_btn_bits = ds_dpad_bits = 0;
    for (int i = 0; i < DS_MAXCTL; i++)
        ds_latched[i] = ds_prev_held[i] = ds_held_now[i] = NO;
    ds_drag_touch = nil; ds_drag_id = -1;
    if ([self dsEnabled]) [self dsLayout];   // pad on/off: pills/panel follow
}
- (void)dsTouchesBegan:(NSSet<UITouch *> *)ts {
    ds_state_load_once();
    if (ds_editing) {   // select + drag; never game input
        for (UITouch *t in ts) {
            if (t.type == UITouchTypeIndirectPointer || ds_drag_touch) continue;
            CGPoint p = [t locationInView:self];
            int hit = [self dsEditHitAt:p];
            if (hit < 0) continue;
            ds_drag_touch = t; ds_drag_id = hit;
            ds_drag_start = p; ds_drag_moved = NO;
            CGPoint c = hit >= DS_EDIT_ID
                ? CGPointMake(CGRectGetMidX([self dsPillFrame:hit - DS_EDIT_ID]),
                              CGRectGetMidY([self dsPillFrame:hit - DS_EDIT_ID]))
                : [self dsCtlCenter:hit];
            ds_drag_offset = CGPointMake(c.x - p.x, c.y - p.y);
            if (hit < DS_MAXCTL) {
                ds_selected = hit; ds_reset_armed = NO;
                [self dsPanelSync];
            }
        }
        [self dsRefresh];
        return;
    }
    for (UITouch *t in ts) {
        if (t.type == UITouchTypeIndirectPointer) continue;
        CGPoint p = [t locationInView:self];
        int hit = [self dsButtonAt:p];
        if (hit >= 0) {
            [_owner setObject:@((unsigned long long)(DS_C_BTN | (uint64_t)hit << 8)) forKey:t];
            continue;
        }
        if (!ds_all_hidden && !ds_ctl_hidden[DS_DPAD_ID] &&
            dist(p, [self dsDpadCenter]) <= [self dsDpadR] * 1.3) {
            [_owner setObject:@(DS_C_DPAD) forKey:t];
            continue;
        }
        CGRect b = self.bounds;
        if (!ds_stick_active && !ds_all_hidden && !ds_ctl_hidden[DS_STICK_ID]) {
            BOOL grab = NO; CGPoint origin = p;
            if (ds_ctl_haspos[DS_STICK_ID]) {   // moved stick: fixed base
                origin = [self dsStickHome];
                grab = dist(p, origin) <= [self dsStickR] * 1.6;
            } else   // default: dynamic stick, centres where the finger lands
                grab = p.x < b.size.width * 0.42 && p.y > b.size.height * 0.42;
            if (grab) {
                [_owner setObject:@(DS_C_STICK) forKey:t];
                ds_stick_active = YES;
                ds_stick_origin = origin; ds_stick_now = p;
                [self dsLayout];
                [self dsInputLog:"stick begin"];
                continue;
            }
        }
        if (!ds_cam_active) {   // anywhere unclaimed: one view touch
            [_owner setObject:@(DS_C_CAM) forKey:t];
            ds_cam_active = YES; ds_cam_last = p;   // anchor = touch-down
            dm_ds_cam_drags++;
            [self dsInputLog:"camera begin"];
        }
    }
    [self dsRecompute];
}
- (void)dsTouchesMoved:(NSSet<UITouch *> *)ts {
    if (ds_editing) {
        for (UITouch *t in ts) {
            if (t != ds_drag_touch) continue;
            CGPoint p = [t locationInView:self], b = CGPointMake(
                self.bounds.size.width, self.bounds.size.height);
            // Drag threshold: a tap to select must not move the
            // control or stamp haspos (which would freeze a default
            // control at a fraction and persist it).
            if (!ds_drag_moved &&
                hypot(p.x - ds_drag_start.x, p.y - ds_drag_start.y) < 8)
                continue;
            ds_drag_moved = YES;
            CGPoint c = CGPointMake(
                ds_clampf(p.x + ds_drag_offset.x, 20, fmax(20, b.x - 20)),
                ds_clampf(p.y + ds_drag_offset.y, 20, fmax(20, b.y - 20)));
            if (ds_drag_id >= DS_EDIT_ID) {
                int k = ds_drag_id - DS_EDIT_ID;
                c = [self dsPillClampCenter:k center:c];
                ds_ui_haspos[k] = YES;
                ds_ui_fx[k] = c.x / b.x; ds_ui_fy[k] = c.y / b.y;
            } else if (ds_drag_id >= 0) {
                ds_ctl_haspos[ds_drag_id] = YES;
                ds_ctl_fx[ds_drag_id] = c.x / b.x;
                ds_ctl_fy[ds_drag_id] = c.y / b.y;
            }
            [self dsLayout];
        }
        return;
    }
    for (UITouch *t in ts) {
        uint64_t v = [_owner objectForKey:t].unsignedLongLongValue;
        int c = (int)(v & 0xff); CGPoint p = [t locationInView:self];
        if (c == DS_C_STICK) ds_stick_now = p;
        else if (c == DS_C_CAM) {
            // Bazomba delta: dx = x - lastX per event, summed raw pt
            // (gain applied once at drain). Anchor follows the event.
            if (!ds_cam_pending_ts) ds_cam_pending_ts = t.timestamp;
            ds_cam_acc_x += p.x - ds_cam_last.x;
            ds_cam_acc_y += p.y - ds_cam_last.y;
            ds_cam_last = p;
        }
    }
    [self dsRecompute];
}
- (void)dsEndTouches:(NSSet<UITouch *> *)ts {
    if (ds_editing) {
        for (UITouch *t in ts) {
            [_owner removeObjectForKey:t]; [_faceOf removeObjectForKey:t];
            if (t == ds_drag_touch) {
                ds_drag_touch = nil;
                if (ds_drag_id >= 0 && ds_drag_moved) ds_state_save("drag");
                ds_drag_id = -1; ds_drag_moved = NO;
            }
        }
        [self dsLayout];
        return;
    }
    for (UITouch *t in ts) {
        uint64_t v = [_owner objectForKey:t].unsignedLongLongValue;
        int c = (int)(v & 0xff);
        if (c == DS_C_STICK) { ds_stick_active = NO; [self dsInputLog:"stick end"]; }
        if (c == DS_C_CAM) {
            // Lift: owner released only; pending delta/remainder stay
            // queued and spread over the next ~4 frames, then axis is 0.
            ds_cam_active = NO;
            [self dsInputLog:"camera end"];
        }
        [_owner removeObjectForKey:t]; [_faceOf removeObjectForKey:t];
    }
    [self dsRecompute];
    [self dsLayout];
}

// ---- controls editor panel ----
- (void)dsReleaseInput {
    [_owner removeAllObjects]; [_faceOf removeAllObjects];
    ds_stick_active = ds_cam_active = NO;
    ds_cam_rx = ds_cam_ry = 0;
    ds_cam_acc_x = ds_cam_acc_y = 0; ds_cam_pending_ts = 0;
    dm_ds_cam_rem_x_milli = dm_ds_cam_rem_y_milli = 0;
    for (int i = 0; i < DS_MAXCTL; i++)
        ds_latched[i] = ds_prev_held[i] = ds_held_now[i] = NO;
    ds_drag_touch = nil; ds_drag_id = -1;
    [self dsPublishZero];
}
- (void)dsEditTapped {
    if (ds_editing || _padOff) return;
    ds_state_load_once();
    [self dsReleaseInput];   // held buttons/latches released on enter
    ds_editing = YES; ds_reset_armed = NO;
    if (ds_selected < 0) ds_selected = DS_ATK;
    [self dsBuildPanel];
    ds_panel.hidden = NO;
    [self dsPanelSync];
    [self dsLayout];
    LOG("[ds-edit] editor opened (game input suppressed)");
}
- (void)dsDoneTapped {
    if (!ds_editing) return;
    [ds_combo_field resignFirstResponder];
    ds_state_save("done");
    ds_editing = NO; ds_reset_armed = NO; ds_selected = -1;
    ds_drag_touch = nil; ds_drag_id = -1;
    if (ds_panel) ds_panel.hidden = YES;
    [self dsReleaseInput];
    [self dsLayout];
    LOG("[ds-edit] editor closed");
}
- (void)dsHideTapped {
    if (ds_editing || _padOff) return;
    ds_state_load_once();
    ds_all_hidden = !ds_all_hidden;
    [self dsReleaseInput];
    ds_state_save(ds_all_hidden ? "hide all" : "show all");
    [self dsLayout];
    LOG("[ds-edit] controls %s", ds_all_hidden ? "hidden (SHOW stays)" : "shown");
}
- (UILabel *)dsPanelLabel:(NSString *)text bold:(BOOL)bold {
    UILabel *l = [UILabel new];
    l.text = text; l.textColor = UIColor.whiteColor;
    l.font = bold ? [UIFont boldSystemFontOfSize:14]
                  : [UIFont systemFontOfSize:13];
    [ds_panel_content addSubview:l];
    return l;
}
- (UIButton *)dsPanelButton:(NSString *)title action:(SEL)action {
    UIButton *b = [UIButton buttonWithType:UIButtonTypeCustom];
    [b setTitle:title forState:UIControlStateNormal];
    [b setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    b.titleLabel.font = [UIFont boldSystemFontOfSize:13];
    b.backgroundColor = [UIColor colorWithWhite:1 alpha:0.16];
    b.layer.cornerRadius = 8;
    [b addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    [ds_panel_content addSubview:b];
    return b;
}
- (void)dsBuildPanel {
    if (ds_panel) return;
    ds_panel = [UIView new];
    ds_panel.backgroundColor = [UIColor colorWithWhite:0 alpha:0.85];
    ds_panel.layer.cornerRadius = 14;
    ds_panel.layer.borderWidth = 1;
    ds_panel.layer.borderColor = [UIColor colorWithWhite:1 alpha:0.3].CGColor;
    ds_panel.clipsToBounds = YES;
    CGRect b = self.bounds;
    CGFloat w = fmin(330, b.size.width - 16), h = fmin(430, b.size.height - 16);
    ds_panel.frame = CGRectMake((b.size.width - w) / 2, 56, w, h);
    [self addSubview:ds_panel];
    ds_panel_head = [UIView new];
    ds_panel_head.backgroundColor = [UIColor colorWithWhite:1 alpha:0.12];
    [ds_panel addSubview:ds_panel_head];
    UILabel *title = [UILabel new];
    title.text = @"Controls editor (drag bar)";
    title.textColor = UIColor.whiteColor;
    title.font = [UIFont boldSystemFontOfSize:14];
    title.userInteractionEnabled = NO;
    title.tag = 99;
    [ds_panel_head addSubview:title];
    UIButton *done = [UIButton buttonWithType:UIButtonTypeCustom];
    [done setTitle:@"DONE" forState:UIControlStateNormal];
    [done setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    done.titleLabel.font = [UIFont boldSystemFontOfSize:14];
    done.backgroundColor = [UIColor colorWithRed:0.1 green:0.45 blue:0.9 alpha:1];
    done.layer.cornerRadius = 8;
    [done addTarget:self action:@selector(dsDoneTapped)
        forControlEvents:UIControlEventTouchUpInside];
    done.tag = 98;
    [ds_panel_head addSubview:done];
    UIPanGestureRecognizer *pan = [[UIPanGestureRecognizer alloc]
        initWithTarget:self action:@selector(dsPanelPan:)];
    [ds_panel_head addGestureRecognizer:pan];
    ds_panel_scroll = [UIScrollView new];
    ds_panel_scroll.showsVerticalScrollIndicator = YES;
    [ds_panel addSubview:ds_panel_scroll];
    ds_panel_content = [UIView new];
    [ds_panel_scroll addSubview:ds_panel_content];
    ds_sel_label = [self dsPanelLabel:@"" bold:YES];
    static NSString *const row_names[7] = { @"Size", @"Opacity",
        @"Left stick sensitivity", @"Camera sensitivity",
        @"Button size (all)", @"Button opacity (all)", @"Turbo speed" };
    static const float row_lo[7] = {0.5f, 0.1f, 0.3f, 0.25f, 0.6f, 0.15f, 5};
    static const float row_hi[7] = {2, 1, 2.5f, 6, 1.6f, 1, 30};
    for (int i = 0; i < 7; i++) {
        ds_row_label[i] = [self dsPanelLabel:row_names[i] bold:NO];
        ds_row_val[i] = [self dsPanelLabel:@"" bold:NO];
        ds_row_val[i].textAlignment = NSTextAlignmentRight;
        ds_row_val[i].textColor = [UIColor colorWithWhite:0.8 alpha:1];
        ds_row_slider[i] = [UISlider new];
        ds_row_slider[i].minimumValue = row_lo[i];
        ds_row_slider[i].maximumValue = row_hi[i];
        ds_row_slider[i].tag = i;
        [ds_row_slider[i] addTarget:self action:@selector(dsSliderChanged:)
            forControlEvents:UIControlEventValueChanged];
        [ds_row_slider[i] addTarget:self action:@selector(dsSliderDone:)
            forControlEvents:UIControlEventTouchUpInside |
                             UIControlEventTouchUpOutside |
                             UIControlEventTouchCancel];
        [ds_panel_content addSubview:ds_row_slider[i]];
    }
    static NSString *const sw_names[3] = { @"Visible", @"Turbo", @"Hold" };
    for (int i = 0; i < 3; i++) {
        ds_sw_label[i] = [self dsPanelLabel:sw_names[i] bold:NO];
        ds_sw[i] = [UISwitch new];
        ds_sw[i].tag = i;
        [ds_sw[i] addTarget:self action:@selector(dsSwitchChanged:)
            forControlEvents:UIControlEventValueChanged];
        [ds_panel_content addSubview:ds_sw[i]];
    }
    ds_del_combo_btn = [self dsPanelButton:@"Delete this combo"
                                    action:@selector(dsDeleteCombo)];
    ds_global_label = [self dsPanelLabel:@"All controls" bold:YES];
    ds_combo_field = [UITextField new];
    ds_combo_field.placeholder = @"Combo, e.g. L+R or ATK+ROLL";
    ds_combo_field.textColor = UIColor.whiteColor;
    ds_combo_field.backgroundColor = [UIColor colorWithWhite:1 alpha:0.14];
    ds_combo_field.layer.cornerRadius = 8;
    ds_combo_field.autocapitalizationType = UITextAutocapitalizationTypeAllCharacters;
    ds_combo_field.autocorrectionType = UITextAutocorrectionTypeNo;
    ds_combo_field.keyboardType = UIKeyboardTypeASCIICapable;
    ds_combo_field.returnKeyType = UIReturnKeyDone;
    [ds_combo_field addTarget:self action:@selector(dsAddCombo)
        forControlEvents:UIControlEventEditingDidEndOnExit];
    [ds_panel_content addSubview:ds_combo_field];
    UIButton *add = [self dsPanelButton:@"Add combo" action:@selector(dsAddCombo)];
    add.tag = 97;
    ds_combo_error = [self dsPanelLabel:@"" bold:NO];
    ds_combo_error.textColor = [UIColor colorWithRed:1 green:0.45 blue:0.45 alpha:1];
    ds_combo_hint = [self dsPanelLabel:
        @"Labels: ATK ROLL HEAVY BLOCK PARRY USE ITEM LOCK MENU - 2H L3 "
        @"UP DOWN LEFT RIGHT (guest names R A ZR L ZL B Y RS PLUS MINUS X LS work too)"
        bold:NO];
    ds_combo_hint.numberOfLines = 3;
    ds_combo_hint.font = [UIFont systemFontOfSize:11];
    ds_combo_hint.textColor = [UIColor colorWithWhite:0.75 alpha:1];
    UIButton *rs = [self dsPanelButton:@"Reset sliders"
                                action:@selector(dsResetSliders)];
    rs.tag = 96;
    UIButton *rp = [self dsPanelButton:@"Reset positions"
                                action:@selector(dsResetPositions)];
    rp.tag = 95;
    ds_reset_all_btn = [self dsPanelButton:@"Reset all"
                                    action:@selector(dsResetAll)];
    ds_note_label = [self dsPanelLabel:
        @"Drag any control to move it. Game input is off while editing."
        bold:NO];
    ds_note_label.numberOfLines = 2;
    ds_note_label.font = [UIFont systemFontOfSize:11];
    ds_note_label.textColor = [UIColor colorWithWhite:0.75 alpha:1];
}
- (void)dsPanelLayout {
    if (!ds_panel) return;
    CGFloat w = ds_panel.bounds.size.width, h = ds_panel.bounds.size.height;
    ds_panel_head.frame = CGRectMake(0, 0, w, 44);
    [ds_panel_head viewWithTag:99].frame = CGRectMake(12, 0, w - 92, 44);
    [ds_panel_head viewWithTag:98].frame = CGRectMake(w - 76, 6, 64, 32);
    ds_panel_scroll.frame = CGRectMake(0, 44, w, h - 44);
    CGFloat cw = w - 24, y = 10;
    ds_sel_label.frame = CGRectMake(12, y, cw, 22); y += 26;
    for (int i = 0; i < 2; i++) {
        ds_row_label[i].frame = CGRectMake(12, y, cw * 0.7, 18);
        ds_row_val[i].frame = CGRectMake(12 + cw * 0.7, y, cw * 0.3, 18);
        ds_row_slider[i].frame = CGRectMake(12, y + 18, cw, 28);
        y += 50;
    }
    for (int i = 0; i < 3; i++) {
        CGFloat x = 12 + i * cw / 3;
        ds_sw_label[i].frame = CGRectMake(x, y, cw / 3 - 4, 18);
        ds_sw[i].frame = CGRectMake(x, y + 20, 52, 31);
    }
    y += 58;
    if (!ds_del_combo_btn.hidden) {
        ds_del_combo_btn.frame = CGRectMake(12, y, cw, 34); y += 42;
    }
    ds_global_label.frame = CGRectMake(12, y, cw, 22); y += 26;
    for (int i = 2; i < 7; i++) {
        ds_row_label[i].frame = CGRectMake(12, y, cw * 0.7, 18);
        ds_row_val[i].frame = CGRectMake(12 + cw * 0.7, y, cw * 0.3, 18);
        ds_row_slider[i].frame = CGRectMake(12, y + 18, cw, 28);
        y += 50;
    }
    ds_combo_field.frame = CGRectMake(12, y, cw - 92, 36);
    [ds_panel_content viewWithTag:97].frame = CGRectMake(12 + cw - 84, y, 84, 36);
    y += 42;
    if (!ds_combo_error.hidden) {
        ds_combo_error.frame = CGRectMake(12, y, cw, 18); y += 22;
    }
    ds_combo_hint.frame = CGRectMake(12, y, cw, 44); y += 48;
    [ds_panel_content viewWithTag:96].frame = CGRectMake(12, y, cw / 2 - 4, 36);
    [ds_panel_content viewWithTag:95].frame =
        CGRectMake(12 + cw / 2 + 4, y, cw / 2 - 4, 36);
    y += 44;
    ds_reset_all_btn.frame = CGRectMake(12, y, cw, 36); y += 44;
    ds_note_label.frame = CGRectMake(12, y, cw, 32); y += 40;
    ds_panel_content.frame = CGRectMake(0, 0, w, y);
    ds_panel_scroll.contentSize = CGSizeMake(w, y);
}
- (void)dsPanelPan:(UIPanGestureRecognizer *)g {
    CGPoint d = [g translationInView:self];
    CGRect f = ds_panel.frame, b = self.bounds;
    f.origin.x = ds_clampf(f.origin.x + d.x, 4, fmax(4, b.size.width - f.size.width - 4));
    f.origin.y = ds_clampf(f.origin.y + d.y, 4, fmax(4, b.size.height - f.size.height - 4));
    ds_panel.frame = f;
    [g setTranslation:CGPointZero inView:self];
}
- (void)dsPanelSync {
    if (!ds_panel) return;
    BOOL has = ds_selected >= 0 && ds_selected < DS_MAXCTL;
    ds_sel_label.text = has
        ? [NSString stringWithFormat:@"Selected: %@ (tap a control)",
              [self dsCtlName:ds_selected]]
        : @"Selected: none (tap a control)";
    if (has) {
        ds_row_slider[0].value = ds_ctl_scale[ds_selected];
        ds_row_slider[1].value = ds_ctl_opacity[ds_selected];
        ds_sw[0].on = !ds_ctl_hidden[ds_selected];
        ds_sw[1].on = ds_ctl_turbo[ds_selected];
        ds_sw[2].on = ds_ctl_hold[ds_selected];
    }
    BOOL stick = ds_selected == DS_STICK_ID;
    for (int i = 0; i < 2; i++) {
        ds_row_slider[i].enabled = has;
        ds_row_slider[i].alpha = has ? 1 : 0.4;
    }
    for (int i = 0; i < 3; i++) {
        ds_sw[i].enabled = has && !(stick && i > 0);   // no turbo/hold stick
        ds_sw[i].alpha = ds_sw[i].enabled ? 1 : 0.4;
        ds_sw_label[i].alpha = ds_sw[i].alpha;
    }
    ds_del_combo_btn.hidden = !(has && ds_selected >= DS_COMBO0);
    ds_combo_error.hidden = !ds_combo_error.text.length;
    ds_row_slider[2].value = ds_g_stick_sens;
    ds_row_slider[3].value = ds_g_cam_sens;
    ds_row_slider[4].value = ds_g_scale;
    ds_row_slider[5].value = ds_g_opacity;
    ds_row_slider[6].value = ds_g_turbo_hz;
    if (!ds_reset_armed)
        [ds_reset_all_btn setTitle:@"Reset all" forState:UIControlStateNormal];
    [self dsPanelValues];
    [self dsPanelLayout];
}
- (void)dsPanelValues {
    if (!ds_panel) return;
    ds_row_val[0].text = [NSString stringWithFormat:@"%.0f%%",
        ds_row_slider[0].value * 100];
    ds_row_val[1].text = [NSString stringWithFormat:@"%.0f%%",
        ds_row_slider[1].value * 100];
    ds_row_val[2].text = [NSString stringWithFormat:@"%.2fx", ds_g_stick_sens];
    ds_row_val[3].text = [NSString stringWithFormat:@"%.2fx", ds_g_cam_sens];
    ds_row_val[4].text = [NSString stringWithFormat:@"%.0f%%", ds_g_scale * 100];
    ds_row_val[5].text = [NSString stringWithFormat:@"%.0f%%", ds_g_opacity * 100];
    ds_row_val[6].text = [NSString stringWithFormat:@"%.0f Hz", ds_g_turbo_hz];
}
- (void)dsSliderChanged:(UISlider *)sl {
    ds_reset_armed = NO;
    float v = sl.value;
    switch (sl.tag) {
        case 0: if (ds_selected >= 0) ds_ctl_scale[ds_selected] = v; break;
        case 1: if (ds_selected >= 0) ds_ctl_opacity[ds_selected] = v; break;
        case 2: ds_g_stick_sens = v; break;
        case 3: ds_g_cam_sens = v; break;
        case 4: ds_g_scale = v; break;
        case 5: ds_g_opacity = v; break;
        case 6: ds_g_turbo_hz = lrintf(v); sl.value = ds_g_turbo_hz; break;
    }
    [self dsPanelValues];
    [self dsLayout];
}
- (void)dsSliderDone:(UISlider *)sl {
    (void)sl;
    ds_state_save("slider");
    [self dsPanelSync];
}
- (void)dsSwitchChanged:(UISwitch *)sw {
    if (ds_selected < 0) return;
    ds_reset_armed = NO;
    switch (sw.tag) {
        case 0: ds_ctl_hidden[ds_selected] = !sw.on; break;
        case 1: ds_ctl_turbo[ds_selected] = sw.on; break;
        case 2: ds_ctl_hold[ds_selected] = sw.on; break;
    }
    ds_latched[ds_selected] = NO;
    ds_state_save("switch");
    [self dsLayout];
    [self dsPanelSync];
}
- (void)dsAddCombo {
    ds_reset_armed = NO;
    uint64_t mask = 0; char text[40]; NSString *err = nil;
    if (!ds_parse_combo(ds_combo_field.text ?: @"", &mask, text, sizeof text, &err)) {
        ds_combo_error.text = err;
        [self dsPanelSync];
        return;
    }
    int slot = -1;
    for (int i = 0; i < DS_MAXCOMBO; i++) if (!ds_combo_used[i]) { slot = i; break; }
    if (slot < 0) {
        ds_combo_error.text = @"Combo limit reached (12)";
        [self dsPanelSync];
        return;
    }
    int id = DS_COMBO0 + slot;
    ds_combo_used[slot] = YES; ds_combo_mask[slot] = mask;
    snprintf(ds_combo_text[slot], sizeof ds_combo_text[slot], "%s", text);
    ds_ctl_haspos[id] = ds_ctl_hidden[id] = NO;
    ds_ctl_turbo[id] = ds_ctl_hold[id] = NO;
    ds_ctl_scale[id] = ds_ctl_opacity[id] = 1;
    ds_selected = id;
    ds_combo_field.text = @"";
    ds_combo_error.text = @"";
    [ds_combo_field resignFirstResponder];
    ds_state_save("combo add");
    LOG("[ds-edit] combo added: %s mask=%#llx", text, (unsigned long long)mask);
    [self dsLayout];
    [self dsPanelSync];
}
- (void)dsDeleteCombo {
    if (ds_selected < DS_COMBO0) return;
    ds_reset_armed = NO;
    int slot = ds_selected - DS_COMBO0;
    LOG("[ds-edit] combo deleted: %s", ds_combo_text[slot]);
    ds_combo_used[slot] = NO; ds_combo_mask[slot] = 0; ds_combo_text[slot][0] = 0;
    ds_latched[ds_selected] = NO;
    ds_selected = -1;
    ds_state_save("combo delete");
    [self dsLayout];
    [self dsPanelSync];
}
- (void)dsResetSliders {
    ds_reset_armed = NO;
    ds_g_stick_sens = ds_g_scale = ds_g_opacity = 1;
    ds_g_cam_sens = ds_env_cam_sens(); ds_g_turbo_hz = 15;
    for (int i = 0; i < DS_MAXCTL; i++)
        ds_ctl_scale[i] = ds_ctl_opacity[i] = 1;   // every control, not just selected
    ds_state_save("reset sliders");
    LOG("[ds-edit] reset sliders (camera sens back to %.2f)", ds_g_cam_sens);
    [self dsLayout];
    [self dsPanelSync];
}
- (void)dsResetPositions {
    ds_reset_armed = NO;
    for (int i = 0; i < DS_MAXCTL; i++) ds_ctl_haspos[i] = NO;
    ds_ui_haspos[0] = ds_ui_haspos[1] = NO;
    ds_state_save("reset positions");
    LOG("[ds-edit] reset positions (default layout spots)");
    [self dsLayout];
    [self dsPanelSync];
}
- (void)dsResetAll {
    if (!ds_reset_armed) {
        ds_reset_armed = YES;
        [ds_reset_all_btn setTitle:@"Tap again to reset ALL"
                          forState:UIControlStateNormal];
        return;
    }
    ds_reset_armed = NO;
    ds_state_defaults();
    ds_selected = -1;
    for (int i = 0; i < DS_MAXCTL; i++) ds_latched[i] = NO;
    ds_state_save("reset all");
    LOG("[ds-edit] reset all (defaults, combos removed)");
    [self dsLayout];
    [self dsPanelSync];
}
