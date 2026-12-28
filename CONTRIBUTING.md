# Contributing to Konos

Konos **1.0 (`main`)** is the stable release branch, while **2.0 (`dev/2.0`)** is in active beta testing for the native zero-libVLC playback engine. Small, focused pull requests are easiest to review; for a large feature or refactor, open an issue first to agree on the approach and target branch.

## Building and testing

Install the Arch/Omarchy dependencies listed in [README.md](README.md#dependencies), then run:

```sh
./bin/build
./bin/test
```

Use `./bin/test -V` for verbose test output. GitHub Actions runs the same build and offscreen test suite on Arch Linux for every push and pull request.

## Guidelines

- Keep the build free of compiler warnings (`-Wall -Wextra`).
- Keep `src/` flat and `CMakeLists.txt` clean (new source files in `src/` are picked up automatically).
- Keep all visible strings wrapped in `tr("...")` with literal strings and update `src/i18n/en.json` (the test suite enforces catalog sync).
- Keep all file open/save/directory dialogs routed through `FileDialogs` (`org.freedesktop.portal.FileChooser`) rather than `QFileDialog`.
- Save user files atomically with `QSaveFile` and `setDirectWriteFallback(false)`.
- Do not commit `build/`, generated files, or `PKGBUILD` recipes (packaging lives in `omacom/omarchy-pkgs`).
- Write short, imperative commit messages ("Fix subtitle sync drag").

## License

Konos is MIT-licensed. By contributing, you agree that your contribution is licensed under the same terms.
