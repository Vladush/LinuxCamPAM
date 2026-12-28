---
title: LINUXCAMPAMD
section: 8
header: LinuxCamPAM System Manager's Manual
footer: LinuxCamPAM 0.9.7.5
date: June 2026
---

<!-- markdownlint-disable MD025 -->

# NAME

linuxcampamd - LinuxCamPAM background daemon

# SYNOPSIS

**linuxcampamd** [**-d**|**--debug**]

**linuxcampamd** **--check-config** [*FILE*]

**linuxcampamd** **--list-cameras**

# DESCRIPTION

**linuxcampamd** is the background service responsible for loading AI models, managing camera hardware access, and processing authentication requests from the PAM module.

It listens on a UNIX socket (`/run/linuxcampam/socket` by default) for requests from **pam_linuxcampam**(8) and **linuxcampam**(1).

# OPTIONS

**-d**, **--debug**
:   Enable debug logging to standard output/syslog.

**--check-config** [*FILE*]
:   Load *FILE* (default: `/etc/linuxcampam/config.ini`) as the daemon does at start and as **pam_linuxcampam**(8) does at a login, and exit.
    The exit status is 0 when both accept the file and 1 when one of them refuses it; the reason is written to standard error.
    A file that does not exist is accepted, because the defaults are used then.
    Run it as root: the check of the owner and the mode of the file is skipped for other users.
    A file that other users cannot read is accepted with a warning: a screen locker runs the PAM module as the user and cannot read such a file. The file must have mode 0644.
    A setting that is not used, for example a misspelled one, gives a warning and does not change the exit status.
    The daemon is not started. It must be the first argument.

**--list-cameras**
:   Print the cameras as the automatic search sees them, one line for each camera, and exit: the type (`ir`, `rgb` or `generic`), a space, and the device (`/dev/videoN`).
    The order is that of the search, which takes the first camera of a type unless a preference names another. **linuxcampam-setup-config** reads this list, so that the daemon and the setup agree on what an IR camera is.
    The daemon is not started, and no configuration is read. It must be the first argument; with a further argument the daemon prints its usage and exits with status 1.

# FILES

*/etc/linuxcampam/config.ini*
:   Configuration file read on startup.

*/usr/share/linuxcampam/models/*
:   Directory containing ONNX AI models (YuNet/SFace).

# LOGGING

Logs are sent to syslog with the tag `linuxcampamd`. Use `journalctl -u linuxcampam` to view logs.

# SEE ALSO

**linuxcampam**(1), **linuxcampam.conf**(5), **pam_linuxcampam**(8)
