# Changelog

## 2.4.2-nokoff.11 - 2026-12-28

### Fixed

- Sending a plate to the printer no longer uploads an older G-code file that had the same name.
- Deleting a filament keeps the flushing volumes and planned colour changes of the remaining filaments.
- Automatic flushing volumes into a support filament are now applied.
- Joining a collaborative painting session can be cancelled at any time, and damaged messages no longer crash the host.
- Uploads, exports and the device page work with file and user names in any language on Windows.
- Damaged settings files and unexpected printer answers no longer stop or hang the application.

## 2.4.2 - 2026-11-23

### Added

- Added Print History and Snapmaker Space Online Models to the home page.
- Added multi-dovetail cutting, mesh subdivision, and optional model shadows.

### Improved

- Improved top-surface paths, overhang speed control, painting responsiveness, and model selection in large scenes.

### Fixed

- Fixed multi-color painting and filament assignment, prime-tower clearance, 3MF/G-code preview consistency, and several platform-specific crashes and startup issues.

## 2.4.1 - 2026-09-25

### Fixed

- Cutting a model now retains painted filament colours, including partial brush-painted facets, mirrored or transformed models, repeated cuts, contour cuts, and tongue-and-groove cuts.
- Newly exposed cut faces no longer inherit paint from nearby model surfaces.
- Contour and groove cuts now retain each model part's filament, material, and volume settings.
