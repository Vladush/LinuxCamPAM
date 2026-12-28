---
title: PAM_LINUXCAMPAM
section: 8
header: LinuxCamPAM System Manager's Manual
footer: LinuxCamPAM 0.9.7.5
date: June 2026
---

<!-- markdownlint-disable MD025 -->

# NAME

pam_linuxcampam - PAM module for face authentication

# SYNOPSIS

`pam_linuxcampam.so`

# DESCRIPTION

**pam_linuxcampam** is a Pluggable Authentication Module (PAM) that authenticates users via face recognition.

It communicates with the `linuxcampamd` service to perform the actual biometric verification. If the face does not match, or the service denies the request (for example during a lockout), it returns `PAM_AUTH_ERR`. If the service is unreachable, gives no answer, or answers with an error (for example its rate limit), it returns `PAM_AUTHINFO_UNAVAIL`. Both typically allow the PAM stack to fall back to password authentication (if configured as `sufficient`).

For a service that needs confirmation (see `require_confirmation` in **linuxcampam.conf**(5)), the module first asks the user to press Enter or to type the password. A typed password is passed on to the next module, and the result is `PAM_IGNORE`. If the prompt is cancelled, or the application returns no answer (for example at the end of its input), the module returns `PAM_AUTH_ERR` and does not contact the service.

# MODULE ARGUMENTS

**no_welcome**
:   Suppresses the welcome message usually displayed upon successful authentication. This overrides any configuration set in `/etc/linuxcampam/config.ini`.

All other configuration is handled via `/etc/linuxcampam/config.ini` to ensure security and centralization.

# KDE LOCK SCREEN

When the PAM service is `kde` and the configuration is set to `single_enter` (or `auto` resolves to it), this module injects an empty string into `PAM_AUTHTOK` upon successful face authentication if the token is previously unset. This is designed to satisfy `pam_kwallet5.so` and bypass its password prompt, allowing for a single-Enter unlock experience.

In `auto` mode, the module determines compatibility by scanning `/etc/pam.d/kde` and `/usr/lib/pam.d/kde` (in that order) to check if an active authentication rule for `pam_kwallet5.so` or `pam_kwallet6.so` is present.

# FILES

*/etc/linuxcampam/config.ini*
:   Configuration file, see **linuxcampam.conf**(5). It must have mode 0644, because a screen locker runs this module as the user. If the module cannot read the file, it returns `PAM_AUTHINFO_UNAVAIL` and writes the reason to the system log.

*/etc/pam.d/common-auth*
:   Typical location for enabling this module.

# SEE ALSO

**pam.conf**(5), **pam.d**(5), **linuxcampamd**(8), **linuxcampam.conf**(5)
