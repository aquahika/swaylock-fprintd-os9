# swaylock

## About this fork

This is a fork of [SL-RU/swaylock-fprintd](https://github.com/SL-RU/swaylock-fprintd),
which adds fingerprint support to [swaylock](https://github.com/swaywm/swaylock).

![The classic dialog: idle, typing, validating, then a shake with a red border](docs/screenshots/classic-demo.gif)

![A full lock screen: a small gray dialog with a padlock and an empty password field, centered on a plain blue background](docs/screenshots/classic-lockscreen.png)

_The classic style on sway 1.8.1 (1920x1200, shown at 50%)._

It makes these changes:

* A fingerprint that does not match is shown in the "wrong" colors with the
  message "No match".
* In the ring style, messages are drawn below the ring instead of inside it.
* `--indicator-style classic` replaces the ring with a retro 1990s desktop-style
  dialog. It is drawn with cairo and uses no image assets and no text. It shows
  one dot per typed character. After a wrong password or fingerprint, the border
  of the password field turns red and the dialog shakes horizontally.

To use the classic style:

    swaylock -f -p --indicator-style classic -c 5f6fae

The compositor must support ext-session-lock-v1, for example sway 1.8 or later.

![Four classic dialogs in a grid](docs/screenshots/classic-states.png)

_The classic style. Top: idle, typing. Bottom: validating, wrong. The red is set
with `--ring-wrong-color ff3b30`, as in the animation above._

![A red ring with "No match" below it](docs/screenshots/ring-no-match.png)

_The ring style after a fingerprint mismatch, with `--ring-wrong-color ff3b30
--text-wrong-color ff3b30`._

The classic style is an original drawing and is not affiliated with any OS vendor.

## About swaylock

swaylock is a screen locking utility for Wayland compositors. It is compatible
with any Wayland compositor which implements the ext-session-lock-v1 Wayland
protocol.

See the man page, [swaylock(1)](swaylock.1.scd), for instructions on using swaylock.

## Release Signatures

Releases are signed with [E88F5E48](https://keys.openpgp.org/search?q=34FF9526CFEF0E97A340E2E40FDE7BE0E88F5E48)
and published [on GitHub](https://github.com/swaywm/swaylock/releases). swaylock
releases are managed independently of sway releases.

## Installation

### From Packages

Swaylock is available in many distributions. Try installing the "swaylock"
package for yours.

### Compiling from Source

Install dependencies:

* meson \*
* wayland
* wayland-protocols \*
* libxkbcommon
* cairo
* gdk-pixbuf2 \*\*
* pam (optional)
* fprintd
* dbus \*
* glib \*
* [scdoc](https://git.sr.ht/~sircmpwn/scdoc) (optional: man pages) \*
* git \*

_\* Compile-time dep_
_\*\* Optional: required for background images other than PNG_

Run these commands:

    meson build
    ninja -C build
    sudo ninja -C build install

On systems without PAM, you need to suid the swaylock binary:

    sudo chmod a+s /usr/local/bin/swaylock

Swaylock will drop root permissions shortly after startup.
