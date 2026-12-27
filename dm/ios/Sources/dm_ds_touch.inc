// dm_ds_touch.inc — hard core 2 phone controls (Dark Souls Remastered,
// title 01004AB00A260000). Included by the classic-engine overlay inside
// DmGamepad's @implementation (scripts/build_tonton_ios.py), so it can use
// the pad's ivars (_owner, _controls, _padOff), shape()/label() and
// publish(). DM_DS_TOUCH=0 restores the stock pad exactly: every hook
// below is gated on dsEnabled and otherwise falls through untouched.
// DM_DS_TOUCH=1 forces it on another title; unset = on only for this
// title. Camera sensitivity: DM_DS_CAM_SENS (default 1.35).
//
// Layout (big labelled keys, 1.3x hit radius, multi-touch: stick +
// camera + button at once, ownership locked at touch-down):
//   ATK=R  ROLL=A  HEAVY=ZR  BLOCK=L  PARRY=ZL  USE=B  ITEM=Y
//   LOCK=RS  MENU=Plus  small: minus, 2H=X, L3, small D-pad.
//   Menus: USE (B) confirms, ROLL (A) goes back, as the game maps them.
//   Dynamic left stick: touch the left-bottom area, the stick centres
//   where the finger lands. Camera: drag anywhere unclaimed,
//   positional offset axis (full tilt 56u/sens, centre follows),
//   immediate finger-follow, no velocity/decay lag, lift centres
//   the axis and the camera stays. Diamond/shoulders hidden.

enum { DS_C_BTN = 20, DS_C_DPAD, DS_C_STICK, DS_C_CAM };
enum { DS_ATK, DS_ROLL, DS_HEAVY, DS_BLOCK, DS_PARRY, DS_USE, DS_ITEM,
       DS_LOCK, DS_MENU, DS_MINUS, DS_2H, DS_L3, DS_N };
static const int ds_bit[DS_N] = { B_R, B_A, B_ZR, B_L, B_ZL, B_B, B_Y,
                                  B_RS, B_PLUS, B_MINUS, B_X, B_LS };
static NSString *const ds_name[DS_N] = { @"ATK", @"ROLL", @"HEAVY", @"BLOCK",
    @"PARRY", @"USE", @"ITEM", @"LOCK", @"MENU", @"-", @"2H", @"L3" };

// Input counters read by the [ds] log line in the renderer (weak extern
// there, so non-iOS builds without DmGamepad still link).
volatile uint64_t dm_ds_input_samples, dm_ds_input_presses, dm_ds_cam_drags;
volatile uint64_t dm_ds_cam_moves, dm_ds_cam_lat_us_total, dm_ds_cam_lat_us_max;
volatile int32_t dm_ds_cam_rx_now, dm_ds_cam_ry_now;

static CAShapeLayer *ds_key[DS_N], *ds_lab_bg;
static CATextLayer *ds_lab[DS_N];
static CAShapeLayer *ds_ring, *ds_knob, *ds_dpad[4];
static BOOL ds_layers_ready;
static CGPoint ds_stick_origin, ds_stick_now, ds_cam_origin, ds_cam_now;
static BOOL ds_stick_active, ds_cam_active;
static double ds_cam_time;
static int32_t ds_cam_rx, ds_cam_ry;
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
- (CGFloat)dsSens {
    static CGFloat s = 0;
    if (!s) {
        const char *e = getenv("DM_DS_CAM_SENS");
        s = e && atof(e) > 0 ? (CGFloat)atof(e) : 1.35;
        if (s < 0.2) s = 0.2; if (s > 4) s = 4;
    }
    return s;
}
- (void)dsEnsureLayers {
    if (ds_layers_ready) return;
    ds_layers_ready = YES;
    ds_ring = shape(_controls); ds_ring.fillColor = k_ringFill.CGColor;
    ds_knob = shape(_controls);
    for (int i = 0; i < DS_N; i++) {
        ds_key[i] = shape(_controls);
        ds_lab[i] = label(ds_key[i], ds_name[i]);
    }
    for (int i = 0; i < 4; i++) ds_dpad[i] = shape(_controls);
}
// Geometry in points. u matches the stock pad's unit (430 pt tall = 1).
- (CGPoint)dsCenter:(int)i {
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
    CGFloat u = self.u;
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
    CGRect s = self.corner; CGFloat u = self.u;
    return CGPointMake(CGRectGetMinX(s) + 158 * u, CGRectGetMaxY(s) - 222 * u);
}
- (CGFloat)dsDpadR { return 36 * self.u; }
- (CGPoint)dsStickHome {
    CGRect s = self.corner; CGFloat u = self.u;
    return CGPointMake(CGRectGetMinX(s) + 96 * u, CGRectGetMaxY(s) - 78 * u);
}
- (CGFloat)dsStickR { return 54 * self.u; }
static CGPathRef dsCircle(CGPoint c, CGFloat r) {
    return CGPathCreateWithEllipseInRect(CGRectMake(c.x - r, c.y - r, 2 * r, 2 * r), NULL);
}
- (void)dsPlaceLabel:(CATextLayer *)t center:(CGPoint)c size:(CGFloat)fs {
    CTFontRef f = CTFontCreateUIFontForLanguage(kCTFontUIFontEmphasizedSystem, fs, NULL);
    t.font = f; t.fontSize = fs;
    CGFloat h = CTFontGetAscent(f) + CTFontGetDescent(f) + CTFontGetLeading(f), w = fs * 4.2;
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
        [self dsPlaceLabel:ds_lab[i] center:c size:(r > 28 * u ? 15 : 12) * u];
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
    CGFloat k = 26 * u;
    ds_knob.bounds = CGRectMake(0, 0, 2 * k, 2 * k);
    CGPathRef kp = dsCircle(CGPointMake(k, k), k);
    ds_knob.path = kp; ds_knob.shadowPath = kp; CGPathRelease(kp);
    [CATransaction commit];
    [self dsRefresh];
}
- (void)dsRefresh {
    if (!ds_layers_ready) return;
    [CATransaction begin]; [CATransaction setDisableActions:YES];
    for (int i = 0; i < DS_N; i++) {
        BOOL on = (ds_btn_bits >> ds_bit[i]) & 1;
        ds_key[i].fillColor = (on ? k_on : k_idle).CGColor;
        ds_lab[i].foregroundColor = (on ? k_textOn : k_text).CGColor;
    }
    static const int db[4] = {B_UP, B_RIGHT, B_DOWN, B_LEFT};
    for (int i = 0; i < 4; i++) {
        BOOL on = (ds_dpad_bits >> db[i]) & 1;
        ds_dpad[i].fillColor = (on ? k_on : k_idle).CGColor;
    }
    CGPoint home = ds_stick_active ? ds_stick_origin : [self dsStickHome];
    CGPoint o = CGPointZero;
    if (ds_stick_active) {
        o = CGPointMake(ds_stick_now.x - home.x, ds_stick_now.y - home.y);
        CGFloat d = hypot(o.x, o.y), R = [self dsStickR];
        if (d > R) { o.x *= R / d; o.y *= R / d; }
    }
    ds_knob.position = CGPointMake(home.x + o.x, home.y + o.y);
    ds_knob.fillColor = (ds_stick_active ? k_on : k_idle).CGColor;
    ds_ring.hidden = ds_knob.hidden = NO;
    [CATransaction commit];
}
- (void)dsApplyLayout {
    [self dsEnsureLayers];
    [CATransaction begin]; [CATransaction setDisableActions:YES];
    for (int b = 0; b < B_N; b++) _key[b].hidden = YES;
    _ring.hidden = _knob.hidden = _swap.hidden = YES;
    _run.hidden = _aim.hidden = _throw.hidden = YES;
    _gas.hidden = _brake.hidden = YES;
    for (int i = 0; i < DS_N; i++) ds_key[i].hidden = NO;
    for (int i = 0; i < 4; i++) ds_dpad[i].hidden = NO;
    [CATransaction commit];
    [self setNeedsLayout];
}
- (int)dsButtonAt:(CGPoint)p {
    int best = -1; CGFloat bd = 1e9;
    for (int i = 0; i < DS_N; i++) {
        CGFloat d = dist(p, [self dsCenter:i]) / ([self dsRadius:i] * 1.3);
        if (d <= 1 && d < bd) { bd = d; best = i; }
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
- (void)dsRecompute {
    uint64_t btn = 0, dpad = 0;
    for (UITouch *t in _owner) {
        uint64_t v = [_owner objectForKey:t].unsignedLongLongValue;
        int c = (int)(v & 0xff);
        if (c == DS_C_BTN) btn |= 1ull << (v >> 8);
        else if (c == DS_C_DPAD) dpad |= [self dsDpadAt:[t locationInView:self]];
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
            CGFloat m = fmin((d - dz) / (R - dz), 1) / d;
            lx = (int32_t)lrint(dx * m * 32767);
            ly = (int32_t)lrint(-dy * m * 32767);
        }
    }
    // Camera: positional drag (usual phone drag-look). Axis follows
    // finger offset from where it landed, immediately, no velocity
    // sampling, no decay queue: the old per-event-delta velocity axis
    // (dx*1890, zeroed 70ms after the last event) stuttered whenever
    // touch events batched and read as lag on device (Video_91).
    // Full tilt at 56u/sens offset; centre follows past full tilt so
    // a long drag keeps turning without lifting. Stop = axis holds
    // only while offset held; lift = centred, camera stays.
    if (ds_cam_active) {
        CGFloat R = 56 * self.u / [self dsSens];
        CGFloat ox = ds_cam_now.x - ds_cam_origin.x;
        CGFloat oy = ds_cam_now.y - ds_cam_origin.y;
        CGFloat d = hypot(ox, oy), dz = 3 * self.u;
        if (d > R) {   // centre follows: keep offset at full tilt
            ds_cam_origin.x += ox * (1 - R / d);
            ds_cam_origin.y += oy * (1 - R / d);
            ox *= R / d; oy *= R / d; d = R;
        }
        if (d <= dz) { ds_cam_rx = ds_cam_ry = 0; }
        else {
            CGFloat m = fmin((d - dz) / (R - dz), 1) / d;
            ds_cam_rx = (int32_t)lrint(ox * m * 32767);
            ds_cam_ry = (int32_t)lrint(-oy * m * 32767);
        }
    }
    dm_ds_cam_rx_now = ds_cam_active ? ds_cam_rx : 0;
    dm_ds_cam_ry_now = ds_cam_active ? ds_cam_ry : 0;
    dm_ds_input_samples++;
    pthread_mutex_lock(&g_mu);
    g_touch_face = btn & 0xf; g_touch_btn = dpad | (btn & ~0xfull);
    g_touch_lx = lx; g_touch_ly = ly;
    g_touch_rx = ds_cam_active ? ds_cam_rx : 0;
    g_touch_ry = ds_cam_active ? ds_cam_ry : 0;
    pthread_mutex_unlock(&g_mu);
    publish();
    [self dsRefresh];
}
- (void)dsTick {   // positional camera needs no decay tick (see dsRecompute)
}
- (void)dsResetState {
    ds_stick_active = ds_cam_active = NO;
    ds_cam_rx = ds_cam_ry = 0;
    ds_btn_bits = ds_dpad_bits = 0;
}
- (void)dsTouchesBegan:(NSSet<UITouch *> *)ts {
    for (UITouch *t in ts) {
        if (t.type == UITouchTypeIndirectPointer) continue;
        CGPoint p = [t locationInView:self];
        int hit = [self dsButtonAt:p];
        if (hit >= 0) {
            [_owner setObject:@(DS_C_BTN | (uint64_t)ds_bit[hit] << 8) forKey:t];
            continue;
        }
        if (dist(p, [self dsDpadCenter]) <= [self dsDpadR] * 1.3) {
            [_owner setObject:@(DS_C_DPAD) forKey:t];
            continue;
        }
        CGRect b = self.bounds;
        if (!ds_stick_active && p.x < b.size.width * 0.42 && p.y > b.size.height * 0.42) {
            [_owner setObject:@(DS_C_STICK) forKey:t];
            ds_stick_active = YES;
            ds_stick_origin = ds_stick_now = p;
            [self dsLayout];
            [self dsInputLog:"stick begin"];
            continue;
        }
        if (!ds_cam_active) {   // anywhere unclaimed: camera drag
            [_owner setObject:@(DS_C_CAM) forKey:t];
            ds_cam_active = YES; ds_cam_origin = ds_cam_now = p;
            ds_cam_rx = ds_cam_ry = 0; ds_cam_time = CACurrentMediaTime();
            dm_ds_cam_drags++;
            [self dsInputLog:"camera begin"];
        }
    }
    [self dsRecompute];
}
- (void)dsTouchesMoved:(NSSet<UITouch *> *)ts {
    for (UITouch *t in ts) {
        uint64_t v = [_owner objectForKey:t].unsignedLongLongValue;
        int c = (int)(v & 0xff); CGPoint p = [t locationInView:self];
        if (c == DS_C_STICK) ds_stick_now = p;
        else if (c == DS_C_CAM) {
            ds_cam_now = p; ds_cam_time = CACurrentMediaTime();
            // touch timestamp -> axis publish latency (same clock:
            // UITouch.timestamp and CACurrentMediaTime are both
            // mach_absolute_time-based seconds).
            double lat = CACurrentMediaTime() - t.timestamp;
            if (lat >= 0 && lat < 1) {
                uint64_t us = (uint64_t)(lat * 1e6);
                dm_ds_cam_moves++;
                dm_ds_cam_lat_us_total += us;
                if (us > dm_ds_cam_lat_us_max) dm_ds_cam_lat_us_max = us;
            }
        }
    }
    [self dsRecompute];
}
- (void)dsEndTouches:(NSSet<UITouch *> *)ts {
    for (UITouch *t in ts) {
        uint64_t v = [_owner objectForKey:t].unsignedLongLongValue;
        int c = (int)(v & 0xff);
        if (c == DS_C_STICK) { ds_stick_active = NO; [self dsInputLog:"stick end"]; }
        if (c == DS_C_CAM) {
            ds_cam_active = NO; ds_cam_rx = ds_cam_ry = 0;
            [self dsInputLog:"camera end"];
        }
        [_owner removeObjectForKey:t]; [_faceOf removeObjectForKey:t];
    }
    [self dsRecompute];
    [self dsLayout];
}
