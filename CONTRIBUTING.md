# Contributing to Konos

Konos is a beta, so small and focused changes are the easiest to review. Bug
reports and fixes are welcome; for a large feature or a rewrite, open an issue
first so we can agree on the shape before you spend time on it.

## Building and testing

The [README](README.md#building) has the dependencies for Arch Linux and
Debian/Ubuntu. The short version:

```sh
mkdir build && cd build
qmake6 ../konos.pro
make -j$(nproc)
./konos

mkdir ../build-tests && cd ../build-tests
qmake6 ../tests/tests.pro
make -j$(nproc)
./konos-tests
```

CI builds the player twice (plain and `CONFIG+=omarchy`) on Arch Linux and runs
the tests. Please run the same commands locally before opening a merge request.

## What to keep in mind

- The project compiles with `-Wall -Wextra` and currently emits no warnings.
  Keep it that way; a new warning is a bug.
- Match the style around you. The code is C++17 with Qt 6 Widgets, and the
  existing files are the style guide.
- New dependencies need a reason. Konos deliberately depends on Qt, libVLC,
  TagLib and the standard library, and nothing else at build time.
- Qt 6.8 is the oldest supported version. If you use an API newer than that,
  guard it with `QT_VERSION_CHECK` and a fallback, the way
  `VideoWidget::snapshot()` does for `QImage::flipped()`.
- If a change is visible to users, add it to `CHANGELOG.md` under the current
  release and update `src/version.h` only when the release is cut.

## Commits and merge requests

- One logical change per commit, with a message that says what changed and why.
- Reference the issue in the merge request description.
- Keep the first line of the commit under ~72 characters; the body can explain
  the reasoning.
- Do not include build output (`build*/`, `dist/`, `.AppImage`) or editor files.

## AI-generated code

You may use AI tools to help write a contribution. If you do, say so in the
merge request, and review and test the result as if you had written it
yourself. You are responsible for its correctness, its licence, and any
third-party code it reproduces. Undisclosed AI-generated code that turns out to
be copied from somewhere else will be removed.

## Licence

Konos is MIT-licensed. By contributing you agree that your contribution is
licensed under the same terms.
