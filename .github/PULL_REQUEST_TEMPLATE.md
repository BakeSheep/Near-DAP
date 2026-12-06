## Summary

<!-- Describe what this pull request changes and why. -->

## Type of Change

- [ ] Bug fix
- [ ] New feature
- [ ] Documentation update
- [ ] Refactor / CI / maintenance

## Verification

- [ ] `python -m unittest discover -s tests -v` passes
- [ ] Firmware builds cleanly against `fbb_ws63` (if C sources or CMake files changed)
- [ ] Hardware tested on E528H-WS63 (if applicable)

## Compliance Checklist

- [ ] No prebuilt `.fwpkg` binaries, credentials, or personal machine paths included
- [ ] New source files include GPLv3 SPDX license headers
- [ ] Modified third-party files under `source/e528h_dap/cmsis_dap/` preserve Arm headers and update `NOTICE`
