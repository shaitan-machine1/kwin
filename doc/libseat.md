# Running KWin on DRM with libseat

Start `kwin_wayland` with `--drm --libseat` to use libseat for primary DRM and
input access. Set `LIBSEAT_BACKEND=seatd` for a seatd broker, for example:

```sh
LIBSEAT_BACKEND=seatd dbus-run-session -- kwin_wayland --drm --libseat
```

Run this from a graphical seat/VT prepared by the session host, with a valid
`XDG_RUNTIME_DIR` and permission to connect to the broker. Do not run a second
broker on devices already managed by another session host. `LIBSEAT_BACKEND=logind`
is also accepted if libseat has that backend. KWin requires an explicit broker
and never falls back to libseat's `builtin` backend or KWin's native session
backends when `--libseat` is selected. Leave `--libseat` off to use KWin's
ordinary backend selection. Nested and headless backends do not use this option.

The seat reported by libseat must match `XDG_SEAT` if supplied. `XDG_VTNR` is
optional; pass the graphical VT number for KWin's VT shortcuts, not the VT of
a parent terminal. KWin can start while the seat is inactive. It opens devices
on activation and releases them before acknowledging deactivation. KWin does
not advertise `wp_drm_lease_device_v1` in this mode. Binding that protocol
requires an independent non-master DRM FD, and KWin does not open a primary
node outside the broker to supply it. This does not disable Xwayland or
ordinary render-node access. Native logind DRM leasing is unchanged. Sleep
notifications and delay inhibitors still use login1.

`kwin-testLibseatSession` exercises selection, activity transitions and FD
ownership with a test double. It does not replace tests using a real broker,
DRM and input devices.
