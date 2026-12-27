---
title: LINUXCAMPAM
section: 1
header: LinuxCamPAM User Manual
footer: LinuxCamPAM 0.9.7.5
date: June 2026
---

<!-- markdownlint-disable MD025 -->

# NAME

linuxcampam - Command line interface for LinuxCamPAM face authentication system

# SYNOPSIS

**linuxcampam** *COMMAND* [*ARGS*...]

# DESCRIPTION

**linuxcampam** is the administration and testing utility for the LinuxCamPAM face authentication system. It communicates with the background daemon (**linuxcampamd**) to enroll users, manage face embeddings, and test authentication configuration.

The daemon ends **add** and **train** after 60 seconds, and at once when the command is stopped with Ctrl-C. Both store the face data only at the end, so a command that is ended early leaves the profile as it was.

# COMMANDS

**add** *USERNAME*
:   Enroll a new user. This limits the face capture to ensure high quality face data is stored.
    The capture is saved when it gets a label. If you answer No to the overwrite
    question, press Ctrl-C at a prompt, or the label cannot be saved, the
    capture is discarded.
    **Requires root privileges.**

**train** [*USERNAME*] [*OPTIONS*]
:   Train or refine the model for a user.
    **Requires root privileges.**

    **--label** *NAME*
    :   Refine a specific embedding label (e.g., "glasses", "dark").
    
    **--new**
    :   Add a new embedding variant for the user.

**test** [*USERNAME*]
:   Test camera capture and authentication. If *USERNAME* is provided, verifies against that user's embeddings. If omitted, your own user is tested.

    *Note:* Testing another user **requires root privileges**.

**list** *USERNAME*
:   List the embedding labels of a user. These are the labels of the configured
    cameras. With an IR or an RGB camera, the labels of both types are shown.
    **Requires root privileges** (unless listing self).

**remove** *USERNAME* **--label** *NAME*
:   Remove a specific embedding variant for a user. It is removed from all face
    data of the user, also from that of a camera that is not configured now.
    **Requires root privileges.**

**show-config**
:   Display the currently active configuration merged from defaults and config file.

**check-kde** [*--brief*]
:   Read-only report of the effective KDE lock-screen behavior. It scans the configuration and PAM stack to determine if the `single_enter` token injection applies.

**debug** [*on*|*off*]
:   Toggle debug logging in the daemon at runtime.

**version**
:   Show client and daemon version information.

**help**
:   Show help message.

# EXIT STATUS

Returns **0** on success, non-zero on error.

# FILES

*/etc/linuxcampam/config.ini*
:   Main configuration file.

*/run/linuxcampam/socket*
:   UNIX socket for daemon communication.

# SEE ALSO

**linuxcampamd**(8), **linuxcampam.conf**(5), **pam_linuxcampam**(8)
