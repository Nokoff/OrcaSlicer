# Changelog

## 2.4.3-nokoff.1 - 2026-12-30

### Added

- The statistics of all plates show the total filament used, from Snapmaker 2.4.3.

### Improved

- G-code is generated faster and with less memory, from Snapmaker 2.4.3.
- The update window shows release notes with formatting and images, also in dark mode.
- Snapmaker Connect is updated to 1.10.7.

### Fixed

- With the prime tower wall gap off, the nozzle travels to the tower before it moves down, so it no longer drags over the print.
- Prime towers at the edge of the bed no longer retract and load filament outside the tower.
- Changing the language in Preferences no longer crashes.
- Opening a second model from a website during a download no longer opens overlapping windows.

## 2.4.2-nokoff.11 - 2026-12-29

### Added

- My Files has a search box (Ctrl+F) that also looks at the folder names of files in sub-folders.

### Fixed

- The update check now offers new Nokoff releases. It asked Snapmaker's servers before and never found them. This is the last release you need to download by hand.
- Models opened from a website can be paused and resumed without crashing or damaging the file, and cannot be saved outside the download folder.
- A full disk, a blocked folder or the login page of a public Wi-Fi no longer crashes the application during downloads and update checks.
- My Files lists the newest files first when a folder has too many to show, up to 2000 instead of 500.
- Downloading several printer files at once no longer replaces files with the same name.
- Preset updates can finish downloading on slow connections.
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
