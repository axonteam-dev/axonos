# Debian Installer frontend experiment

The local Debian amd64 installer ISO provides the actual `cdebconf` and `newt`
programs used in this experiment. `axonos.templates` and `axonos-preview.sh`
are AxonOS-specific inputs to that frontend, not a replacement or a claim that
the complete Debian Installer works on AxonOS.

`build-full-test.py` builds a separate compatibility image from that exact ISO
and an AxonOS kernel. It includes the original Debian `/init`, `main-menu` and
other initrd components, with a small entrypoint wrapper and tracing enabled
in the `start-udev` shebang; it does not
rebrand them or convert Debian's backend into an AxonOS installer. The test
must run without a real disk or network. A successful frontend launch alone
is not evidence that partitioning or installing AxonOS works.

The optional `--axon-devfs-adapter` changes this **test image only** to skip
`udevadm trigger`, `udevadm settle`, and the Linux devpts mount. AxonOS has
boot-time devfs entries and a `/dev/pts` implementation, but the mount ABI and
Linux device events differ. This is a diagnostic adapter, not a udev
implementation, hotplug support or proof that Debian hardware detection works.

The first local experiment used `debian-13.8.0-amd64-netinst.iso` with
SHA-256 `3770c7a54890f7574a68a8b402e553806a81d6bccfb379554caad3a9a857931e`.
This fingerprint identifies the input used; it is **not** verification of
the image's authenticity. Its `/install.amd/initrd.gz` supplied the original
binary frontend and dependencies. The source ISO is not modified or bundled.

The Debian installer contains separately licensed components and Linux-specific
modules, partitioning and operating-system installation steps. Do not copy its
whole backend, rename it and expose it as an AxonOS installer: that can install
the wrong OS or damage a disk. This preview has no disk operations. The separate
AxonOS installer is available as `axon-install-tui`; it erases the selected
whole disk after explicit confirmation.
