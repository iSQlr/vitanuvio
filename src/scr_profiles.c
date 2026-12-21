/* "Who's watching?": the Nuvio account's profiles as round avatars (their
 * pictures from Nuvio's avatar catalog, else an initial on the profile colour).
 * Picking one switches Home, Library, Continue Watching and add-ons to it. */
#include "vn.h"
#include "account.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    VnScreen base;
    int at_start;     /* shown when the app opens: continue to Home */
    int focus;
    VnChoice choice;
    int manage_index;
    int manage_pos;
    int delete_dialog;
    int delete_shown;
    int delete_focus;
    int pin_action;
    int pin_index;
    int verify_waiting;
    int pending_select_index;
    char current_pin[16];
} Profiles;

static AsColor hex_color(const char *hex, AsColor def) {
    if (!hex || !*hex) return def;
    if (*hex == '#') hex++;
    char *end = NULL;
    unsigned long v = strtoul(hex, &end, 16);
    return end && end - hex == 6 ? as_hex((uint32_t)v) : def;
}

void vn_profile_avatar(int pos, float cx, float cy, float rad, float alpha) {
    const char *name = account_profile_name_at(pos, NULL);
    const char *url = account_profile_avatar_at(pos);
    AsColor col = hex_color(account_profile_color_at(pos), as_hex(0x1E88E5));
    as_alpha_push(alpha);
    float fade = 0;
    const AsImage *img = url ? img_circle(url, (int)(rad * 2 + 0.5f), &fade) : NULL;
    if (img) {
        as_circle(cx, cy, rad, hex_color(account_profile_avatar_bg_at(pos), col));
        as_image(img, as_rect(cx - rad, cy - rad, rad * 2, rad * 2), 1.f - fade);
    } else {
        as_circle(cx, cy, rad, col);
        char ini[8] = "?";
        if (name && *name) {   /* first character, whole UTF-8 sequence */
            int n = 1;
            unsigned char c = (unsigned char)name[0];
            if (c >= 0xF0) n = 4; else if (c >= 0xE0) n = 3; else if (c >= 0xC0) n = 2;
            snprintf(ini, sizeof ini, "%.*s", n, name);
            if (n == 1 && ini[0] >= 'a' && ini[0] <= 'z') ini[0] = (char)(ini[0] - 32);
        }
        int px = (int)AS_CLAMP(rad * 0.95f, 12.f, 64.f);
        as_text(ini, cx, as_text_center_y(cy, px, AS_W_BOLD), px, AS_W_BOLD, as_hex(0xFFFFFF), AS_AL_CENTER);
    }
    as_alpha_pop();
}

static void add_name_done(const char *text, void *ud) {
    if (text) account_profile_add(text);
    (void)ud;
}

static void rename_done(const char *text, void *ud) {
    Profiles *p = ud;
    if (text) account_profile_rename(p->manage_index, text);
}

static void pin_new_done(const char *text, void *ud) {
    Profiles *p = ud;
    if (text) account_profile_set_pin(p->pin_index, text, p->current_pin);
    memset(p->current_pin, 0, sizeof p->current_pin);
}

static void pin_current_done(const char *text, void *ud) {
    Profiles *p = ud;
    if (!text) {
        memset(p->current_pin, 0, sizeof p->current_pin);
        return;
    }
    if (p->pin_action == 2) {
        account_profile_clear_pin(p->pin_index, text);
        return;
    }
    snprintf(p->current_pin, sizeof p->current_pin, "%s", text);
    vn_text_open("New profile PIN", "", 1, pin_new_done, p);
}

static void profile_pin_done(const char *text, void *ud) {
    Profiles *p = ud;
    if (!text) return;
    p->pending_select_index = p->pin_index;
    p->verify_waiting = 1;
    account_profile_verify_pin(p->pin_index, text);
    if (account_profile_operation_state() != 1) p->verify_waiting = 0;
}

static void open_pin_prompt(Profiles *p, int profile_index, int pin_enabled, int clear_pin) {
    p->pin_index = profile_index;
    p->pin_action = clear_pin ? 2 : 1;
    memset(p->current_pin, 0, sizeof p->current_pin);
    if (pin_enabled)
        vn_text_open(clear_pin ? "Current profile PIN" : "Current profile PIN", "", 1, pin_current_done, p);
    else
        vn_text_open("New profile PIN", "", 1, pin_new_done, p);
}

static void open_avatar_choice(Profiles *p) {
    int n = account_avatar_count();
    if (n <= 0) {
        vn_toast("Avatar catalog is loading. Try again after sync");
        account_sync_now();
        return;
    }
    const char *opts[65];
    char labels[65][96];
    opts[0] = "No picture (use initial)";
    int selected = 0;
    const char *current = account_profile_avatar_id_at(p->manage_pos);
    for (int i = 0; i < n && i < 64; i++) {
        const char *name = account_avatar_name_at(i);
        if (name && strcmp(name, "Avatar"))
            snprintf(labels[i + 1], sizeof labels[i + 1], "%s", name);
        else
            snprintf(labels[i + 1], sizeof labels[i + 1], "Avatar %d", i + 1);
        opts[i + 1] = labels[i + 1];
        const char *id = account_avatar_id_at(i);
        if (current && id && !strcmp(current, id)) selected = i + 1;
    }
    vn_choice_open(&p->choice, "Choose picture", opts, AS_MIN(n, 64) + 1, selected, 2);
}

static void open_manage(Profiles *p, int pos) {
    int index = 0;
    if (!account_profile_name_at(pos, &index)) return;
    p->manage_pos = pos;
    p->manage_index = index;
    const char *opts[5];
    int n = 0;
    opts[n++] = "Edit name";
    opts[n++] = "Change picture";
    opts[n++] = account_profile_pin_enabled_at(pos) ? "Change PIN" : "Set PIN";
    if (account_profile_pin_enabled_at(pos)) opts[n++] = "Remove PIN";
    if (index != 1) opts[n++] = "Delete profile";
    char title[80];
    snprintf(title, sizeof title, "Manage %s", account_profile_name_at(pos, NULL));
    vn_choice_open(&p->choice, title, opts, n, 0, 1);
}

static void select_profile(Profiles *p, int idx) {
    int pos = -1;
    const char *name = NULL;
    for (int i = 0; i < account_profile_count(); i++) {
        int candidate = 0;
        const char *n = account_profile_name_at(i, &candidate);
        if (candidate == idx) { pos = i; name = n; break; }
    }
    if (pos < 0) return;
    if (idx != account_profile()) {
        account_set_profile(idx);
        char msg[160];
        snprintf(msg, sizeof msg, "Watching as %s", name ? name : "profile");
        vn_toast_ok(msg);
    }
    if (p->at_start) vn_replace(1, scr_main_create());
    else vn_pop();
}

static void choose(Profiles *p, int i) {
    if (account_profile_operation_state() == 1) {
        vn_toast("Wait for the profile update to finish");
        return;
    }
    int n = account_profile_count();
    if (i >= n) {
        vn_text_open("Add profile", "", 0, add_name_done, p);
        return;
    }
    int idx = 0;
    account_profile_name_at(i, &idx);
    if (account_profile_pin_enabled_at(i) && (idx != account_profile() || p->at_start)) {
        p->pin_index = idx;
        vn_text_open("Profile PIN", "", 1, profile_pin_done, p);
        return;
    }
    select_profile(p, idx);
}

static void badge(float cx, float cy, float r) {   /* the active profile's gold mark */
    as_circle(cx, cy, r + 2, as_hex(0x0E1F1E));
    as_circle(cx, cy, r, as_hex(0xF2B92E));
    as_icon_star_fill(cx, cy, r * 1.15f, as_hex(0x3A2A00));
}

static void profiles_frame(VnScreen *s) {
    Profiles *p = (Profiles *)s;
    if (p->verify_waiting) {
        int state = account_profile_operation_state();
        if (state == 2) {
            p->verify_waiting = 0;
            select_profile(p, p->pending_select_index);
            return;
        }
        if (state < 0) p->verify_waiting = 0;
    }
    int n = account_profile_count();
    int items = n + (n < 6 ? 1 : 0);   /* + Add Profile */
    if (items < 1) items = 1;
    p->focus = AS_CLAMP(p->focus, 0, items - 1);
    int modal = p->choice.open || p->delete_dialog || p->verify_waiting;
    if (!modal && as_nav(AS_LEFT)) p->focus = (p->focus + items - 1) % items;
    if (!modal && as_nav(AS_RIGHT)) p->focus = (p->focus + 1) % items;
    bool pick = !modal && as_pressed(AS_CONFIRM);
    if (!modal && (as_pressed(AS_TRIANGLE) || as_pressed(AS_SQUARE)) && n > 0) open_manage(p, p->focus);
    if (!modal && as_pressed(AS_BACK)) {
        if (p->at_start && account_profile_pin_enabled_at(account_profile_pos()))
            vn_toast("Enter the active profile PIN to continue");
        else if (p->at_start) vn_replace(1, scr_main_create());
        else vn_pop();
        return;
    }

    /* backdrop: deep teal, lighter towards the top centre */
    as_fill_v(as_rect(0, 0, 960, 544), 0, as_hex(0x16302C), as_hex(0x0A1416));
    as_glow(480, 120, 520, 300, as_hexa(0x2C5A50, 0.45f));
    as_glow(480, 560, 600, 200, as_hexa(0x000000, 0.35f));

    as_text("Who's watching?", 480, as_text_center_y(104, 40, AS_W_SEMIBOLD), 40, AS_W_SEMIBOLD, as_hex(0xFFFFFF), AS_AL_CENTER);
    as_text("Select a profile to continue", 480, as_text_center_y(140, 16, AS_W_MEDIUM), 16, AS_W_MEDIUM, as_hexa(0xFFFFFF, 0.72f), AS_AL_CENTER);

    float step = AS_MIN(220.f, 900.f / (float)items);
    float rad = AS_MIN(58.f, step * 0.34f);
    float x0 = 480 - step * (items - 1) * 0.5f, cy = 262;
    for (int i = 0; i < items; i++) {
        float cx = x0 + step * i;
        float f = as_spring_from(as_idx(as_id("vn.prof.f"), i), 0.f, p->focus == i ? 1.f : 0.f, AS_SPRING_SOFT);
        float r = rad * (1.f + 0.06f * f);
        AsRect hit = as_rect(cx - step * 0.5f, cy - rad - 10, step, rad * 2 + 90);
        AsGesture g = modal ? AS_G_NONE : as_touch_item(as_idx(as_id("vn.prof.item"), i), hit, 0);
        if (g == AS_G_TAP) { p->focus = i; pick = true; }
        else if (g == AS_G_LONG_PRESS && i < n) { p->focus = i; open_manage(p, i); }
        if (i < n) {
            if (f > 0.01f) as_ring(cx, cy, r + 7, 3.5f, as_hexa(0xFFFFFF, f));
            vn_profile_avatar(i, cx, cy, r, 1.f);
            int idx = 0;
            const char *name = account_profile_name_at(i, &idx);
            if (idx == account_profile()) badge(cx + r * 0.72f, cy + r * 0.72f, AS_MAX(9.f, r * 0.17f));
            AsColor nc = p->focus == i ? as_hex(0xFFFFFF) : as_hexa(0xFFFFFF, 0.82f);
            as_text_fit(name ? name : "", cx, as_text_center_y(cy + rad + 32, 18, AS_W_SEMIBOLD), step - 12, 18, AS_W_SEMIBOLD, nc, AS_AL_CENTER);
            if (idx == 1 || account_profile_pin_enabled_at(i)) {
                const char *tag = idx == 1
                    ? (account_profile_pin_enabled_at(i) ? "PRIMARY  ·  PIN" : "PRIMARY")
                    : "PIN LOCKED";
                as_text(tag, cx, as_text_center_y(cy + rad + 56, 12, AS_W_BOLD), 12, AS_W_BOLD,
                        idx == 1 ? as_hex(0xE9B949) : as_hexa(0xFFFFFF, 0.7f), AS_AL_CENTER);
            }
        } else {   /* Add Profile */
            if (f > 0.01f) as_ring(cx, cy, r + 7, 3.5f, as_hexa(0xFFFFFF, f));
            as_circle(cx, cy, r, as_hexa(0xFFFFFF, 0.14f));
            float k = r * 0.32f;
            as_line(cx - k, cy, cx + k, cy, 3, as_hexa(0xFFFFFF, 0.7f));
            as_line(cx, cy - k, cx, cy + k, 3, as_hexa(0xFFFFFF, 0.7f));
            as_text("Add Profile", cx, as_text_center_y(cy + rad + 32, 18, AS_W_SEMIBOLD), 18, AS_W_SEMIBOLD,
                    as_hexa(0xFFFFFF, p->focus == i ? 1.f : 0.72f), AS_AL_CENTER);
        }
    }
    if (n == 0)
        as_text("Loading your profiles\xE2\x80\xA6", 480, 420, 16, AS_W_MEDIUM, as_hexa(0xFFFFFF, 0.6f), AS_AL_CENTER);
    as_text("Hold a profile to manage it", 480, as_text_center_y(508, 14, AS_W_MEDIUM), 14, AS_W_MEDIUM, as_hexa(0xFFFFFF, 0.5f), AS_AL_CENTER);
    if (account_profile_operation_state() == 1 && !p->verify_waiting)
        as_text("Saving profile\u2026", 480, as_text_center_y(478, 14, AS_W_MEDIUM), 14, AS_W_MEDIUM, as_hexa(0xFFFFFF, 0.7f), AS_AL_CENTER);
    if (p->verify_waiting)
        as_text("Checking profile PIN\u2026", 480, as_text_center_y(478, 14, AS_W_MEDIUM), 14, AS_W_MEDIUM, as_hexa(0xFFFFFF, 0.7f), AS_AL_CENTER);
    if (pick) choose(p, p->focus);

    int choice = vn_choice_frame(&p->choice);
    if (choice >= 0) {
        int menu = p->choice.tag;
        int reopened = 0;
        if (menu == 1) {
            if (choice == 0) {
                const char *name = account_profile_name_at(p->manage_pos, NULL);
                vn_text_open("Profile name", name ? name : "", 0,
                             rename_done, p);
            } else if (choice == 1) { open_avatar_choice(p); reopened = p->choice.open; }
            else if (account_profile_pin_enabled_at(p->manage_pos) && choice == 3) {
                open_pin_prompt(p, p->manage_index, 1, 1);
            } else if (choice == (account_profile_pin_enabled_at(p->manage_pos) ? 4 : 3)) {
                p->delete_dialog = 1;
                p->delete_shown = 0;
                p->delete_focus = 0;
            } else {
                open_pin_prompt(p, p->manage_index, account_profile_pin_enabled_at(p->manage_pos), 0);
            }
        } else if (menu == 2) {
            account_profile_set_avatar(p->manage_index, choice - 1);
        }
        if (!reopened) vn_choice_free(&p->choice);
    }

    if (p->delete_dialog) {
        bool fresh = !p->delete_shown;
        p->delete_shown = 1;
        if (!fresh) {
            if (as_nav(AS_LEFT)) p->delete_focus = 0;
            if (as_nav(AS_RIGHT)) p->delete_focus = 1;
        }
        AsDialog d = { "Delete profile?",
                       "This removes the profile from Nuvio and deletes only its local profile files.",
                       "Cancel", "Delete", true, p->delete_focus };
        int answer = -1;
        if (!fresh && as_pressed(AS_CONFIRM)) answer = p->delete_focus;
        if (!fresh && as_pressed(AS_BACK)) answer = 0;
        d.focus = p->delete_focus;
        as_input_consume();
        int touch_answer = as_dialog(as_id("vn.prof.delete"), &d, 1.f);
        if (!fresh && touch_answer >= 0) answer = touch_answer;
        if (answer >= 0) {
            p->delete_dialog = 0;
            if (answer == 1) account_profile_delete(p->manage_index);
        }
    }
}

static void profiles_destroy(VnScreen *s) {
    Profiles *p = (Profiles *)s;
    vn_choice_free(&p->choice);
    memset(p->current_pin, 0, sizeof p->current_pin);
}

VnScreen *scr_profiles_create(int at_start) {
    Profiles *p = calloc(1, sizeof(Profiles));
    if (!p) return NULL;
    p->base.frame = profiles_frame;
    p->base.destroy = profiles_destroy;
    p->at_start = at_start;
    p->focus = account_profile_pos();
    const char *f = getenv("VN_PROFILE_FOCUS");
    if (f) p->focus = atoi(f);
    return &p->base;
}
