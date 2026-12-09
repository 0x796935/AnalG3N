# Contributing

AnalG3N is licensed under GPL-3.0-or-later and owner-controlled. By submitting a contribution you agree to license it under GPL-3.0-or-later. Small, focused pull requests are welcome.

## What we accept

- Original code, original findings and original tooling.
- Material derived from **public** protocol documentation, public specifications, or
  interfaces you documented yourself by black-box observation of your own hardware.
- Bug reports and test cases that reproduce a problem on a supported build.

## What we do not accept

- Code, strings, assets or documentation taken from a closed-source or proprietary
  product, whether decompiled, extracted, scraped or copied by hand.
- Redistributed vendor binaries, installers, blobs or firmware images.
- Anything gated behind an account, a paid plugin licence or a per-device lock.
- Changes that add references to commercial third-party products by name.

If a contribution mixes original work with material of that kind, the whole pull request
is closed rather than partially merged — we cannot verify the boundary of a fragment.

## How to submit

1. Fork, branch from the current `main`, and keep the change scoped to one concern.
2. Rebase on `main` before opening the pull request; `main` requires a linear history and
   branches that are up to date, so a stale branch cannot be merged.
3. Run the suites locally:

   ```sh
   python3 -m unittest discover -s mods/tests -p 'test_odji_ctl.py'
   cd sdr && gcc -O2 -Wall analog_routes.c test_analog_routes.c -o /tmp/t && /tmp/t
   ```

   CI runs the same commands; a required `test` check must be green.
4. Describe what you measured or changed, and on which hardware and firmware build.
   "It works for me" is not a test result; name the device, the build and what you ran.

## Scope and tone

Findings state what was observed, on which unit, with which method — and stay scoped to
that. Negative results are reported as "not observed on this build", not as general claims.
Documentation is written as reference material: no session logs, no narrative, no
commentary about how material was obtained.
