# Submission checklist

Source: QNX Global Hackathon official rules (qnx.devpost.com/rules), read Dec 8 2026. Tick only from the running system, never from intent.

**Deadline:** Dec 15 2026, 2:00 PM ET (19:00 UTC, 20:00 Lagos). Category: Open-Source Contribution & Ports. Bonus: Best use of QNX-specific Technologies (and optionally Best Codelab/Tutorial).

## Must have (a missing item can fail the entry)

| # | Requirement (rules wording, shortened) | Where we meet it | Status |
|---|---|---|---|
| 1 | Runs on or targets QNX 8.0 (any supported hardware incl. QEMU) | gt-plant, gt-relay, gt-breaker, gt-panel on QNX 8.0 QEMU x86_64; aarch64le builds | running on QEMU |
| 2 | Repo shows it genuinely builds for or runs on QNX 8.0, not just named | port/, deploy/, src/qnx, evidence/live, spikes | in repo |
| 3 | Public repo on GitHub, open source licence file visible in the About section | GPL-3.0 LICENSE at root | repo private until submit day |
| 4 | New repo created in the window (Nov 2 to Dec 15), not a fork of the upstream | jenzylove/gridtrip created Dec 8; upstream fetched at a pinned tag | done |
| 5 | Ports category: repo contains the porting work: patches or porting layer, QNX build files, build and run instructions, documentation | port/patches, port/cmake, port/build.sh, README (to write) | README pending |
| 6 | Ports category: upstream project URL on the form | https://github.com/mz-automation/libiec61850 | ready |
| 7 | Build and run instructions naming the QNX version, the target (hardware or QEMU) and the toolchain | README | pending |
| 8 | Text description of features and functionality | Devpost form | pending |
| 9 | Demo video under 3 minutes, public on YouTube, shows the project running on the device it was built for, no third party trademarks or copyrighted music | video | pending |
| 10 | Evidence of QNX use: name the files, functions, output or video moments that show the QNX connection | README QNX evidence section + description | pending |
| 11 | One category selected on the form | Open-Source Contribution & Ports | ready |
| 12 | All materials in English | all | ok |
| 13 | Original work, third party code used within its licence | GPL-3.0, upstream attribution | ok |
| 14 | Project installs and runs consistently and works as shown in the video | deploy/ scripts, fresh rebuild test | pending |
| 15 | Entrant registered on Devpost (Join hackathon) | owner | **owner to do** |

## Optional (not required)

| # | Item | Plan |
|---|---|---|
| 16 | Pull request URL, "if you opened one" | Upstream has GitHub pull requests switched off; optional, the README says so; contact MZ Automation only if the owner agrees |
| 17 | Best Codelab/Tutorial URL (bonus) | Possible: a QNX 8.0 tutorial written in the window |
| 18 | Best use of QNX-specific technologies (bonus) | No form field; judged from the entry: message passing, pulses, resource managers, real time priorities, runmasks, security policy, SLM |

## Judging reminders

Stage one pass or fail: fits the theme and really uses QNX. Stage two, equal weight: Technological Implementation, Design, Potential Impact, Innovation and AI Creativity. Judges may only read the description and watch the video; they are not required to run it.
