# Opt-in backport for fingerprint unlock. Remove once the system fprintd
# honors G_DBUS_MESSAGE_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION itself.
{ fprintd, fetchpatch2 }:
assert fprintd.version == "1.94.5";
fprintd.overrideAttrs (old: {
  patches = (old.patches or [ ]) ++ [
    (fetchpatch2 {
      url = "https://gitlab.freedesktop.org/libfprint/fprintd/-/commit/ad7cebcbad8e2536fb9ce41fc408e632fa6d600a.patch";
      hash = "sha256-XuvO0cIOeAS3fypw2uddtuPVtvxDC/AL8UIDX4rLOJY=";
    })
  ];
})
