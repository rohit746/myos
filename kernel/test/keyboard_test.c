// Key state shared by several keyboards (keyboard.c).

#include <keyboard.h>
#include <ktest.h>

static void drain(void) {
    struct key_event ev;
    while (keyboard_read(&ev)) {}
}

// Press `key` on `kb` and return the character the event types.
static char type_key(struct keyboard_keys *kb, uint8_t key) {
    struct key_event ev = {0};
    drain();
    keyboard_report(kb, key, true);
    keyboard_read(&ev);
    keyboard_report(kb, key, false);
    drain();
    return ev.ch;
}

KTEST(shift_held_on_another_keyboard) {
    struct keyboard_keys a = {0}, b = {0};
    drain();
    keyboard_report(&a, KEY_LSHIFT, true);
    keyboard_report(&b, KEY_LSHIFT, true);
    keyboard_report(&a, KEY_LSHIFT, false);
    KEXPECT_EQ(keyboard_mods() & KMOD_SHIFT, KMOD_SHIFT);
    KEXPECT_EQ(type_key(&b, KEY_A), 'A');
    keyboard_report(&b, KEY_LSHIFT, false);
    KEXPECT_EQ(keyboard_mods() & KMOD_SHIFT, 0);
    KEXPECT_EQ(type_key(&b, KEY_A), 'a');
}

KTEST(key_repeat_is_not_a_second_holder) {
    struct keyboard_keys a = {0};
    drain();
    keyboard_report(&a, KEY_LCTRL, true);
    keyboard_report(&a, KEY_LCTRL, true); // typematic repeat
    keyboard_report(&a, KEY_LCTRL, false);
    KEXPECT_EQ(keyboard_mods() & KMOD_CTRL, 0);
    drain();
}

KTEST(release_from_another_keyboard_is_ignored) {
    // A keyboard letting go of a key it never pressed (it was down before
    // boot, say) does not release it for the keyboard that holds it.
    struct keyboard_keys a = {0}, b = {0};
    drain();
    keyboard_report(&a, KEY_RSHIFT, true);
    keyboard_report(&b, KEY_RSHIFT, false);
    KEXPECT_EQ(keyboard_mods() & KMOD_SHIFT, KMOD_SHIFT);
    keyboard_report(&a, KEY_RSHIFT, false);
    KEXPECT_EQ(keyboard_mods() & KMOD_SHIFT, 0);
    drain();
}

KTEST(unplugged_keyboard_releases_only_its_keys) {
    struct keyboard_keys a = {0}, b = {0};
    drain();
    keyboard_report(&a, KEY_LSHIFT, true);
    keyboard_report(&a, KEY_LCTRL, true);
    keyboard_report(&b, KEY_LSHIFT, true);
    keyboard_release_all(&a);
    KEXPECT_EQ(keyboard_mods() & (KMOD_SHIFT | KMOD_CTRL), KMOD_SHIFT);
    KEXPECT_EQ(type_key(&b, KEY_A), 'A');
    keyboard_release_all(&b);
    KEXPECT_EQ(keyboard_mods() & (KMOD_SHIFT | KMOD_CTRL), 0);
    drain();
}
