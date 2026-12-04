# Pilot Light contributor guidance for agents

## Working approach

- Read the relevant implementation, callers, and data consumers before changing it. Treat the current source as evidence of behavior; old chats and generated documentation may describe an earlier revision.
- Prefer small, direct changes that fit existing code. Avoid speculative features, generic frameworks, callback registries, and new dependencies unless the task benefits concretely.
- Add a file only when it gives a coherent responsibility or substantially improves navigation. File length alone is insufficient. Prefer existing sections and a few meaningful helpers; do not fragment a readable operation into trivial functions.
- Keep cleanup and behavior changes distinguishable. Explain intentional changes in output, ordering, ownership, or resource lifetime.
- Preserve the user's work and current branch. Leave changes uncommitted unless committing is requested; do not create or rename branches merely to impose a convention on an existing task.
- Continue authorized routine work without repeatedly asking permission. Ask when missing intent changes the result or an action exceeds the requested scope.
- Report what changed, why it helps, what actually ran, and remaining limits. Do not equate successful compilation with visual correctness or claim a backend was tested through shader translation alone.

## Project shape and boundaries

Pilot Light is a lightweight native framework, primarily C, with most functionality in extensions. Keep the small core in `src/` small. `extensions/` contains extension implementations and public interfaces; `libs/` contains reusable standalone libraries; `shaders/` contains GPU programs; `sandbox/` contains development applications; `tests/` contains library and system tests. Follow the local language and build settings rather than assuming every target uses the same C standard.

Preserve the extension API registry, version conventions, load/unload behavior, and opaque public boundaries. Avoid exposing renderer internals merely to simplify one caller. Use the existing memory, containers, logging, profiling, asset, VFS, and graphics abstractions when appropriate. Reuse established deferred GPU deletion and synchronization paths; do not replace a lifetime guarantee with an unexplained wait or remove a wait without tracing its consumers.

A change to a shared graphics contract must account for its backend implementations and shader interfaces. Keep platform-specific work within the established platform/backend boundaries. Do not promise Windows, Linux, or macOS parity without the corresponding evidence.

## C style

- Use meaningful names, four-space indentation, one variable declaration per line, spaces around binary operators and after commas, and opening braces on a new line for normal multiline scopes.
- Keep short, obvious inline functions compact where neighboring code does. Put the return type above a normal function definition; keep declarations on one line when readable. Inputs precede output arguments.
- Public functions use `pl_snake_case`; internal functions use `pl__snake_case` and appropriate internal linkage. Struct typedefs use names such as `plScene`, with a matching `_plScene` tag. Forward-declare public structs when possible.
- Group large structs into meaningful sections and align declarations within a section. Keep private members at the end under `// [INTERNAL]`, with the established underscore prefix. Prefer pointers for substantial structs and values for small types where the API already does so.
- Use the established integer typedef plus separately declared enum pattern. Follow the enum-tag convention of the surrounding file; the wiki and current files differ here. Do not rename enum tags as incidental cleanup.
- Follow the local variable prefixes: `i` int, `u` uint32, `ul` uint64, `sz` size_t, `b` bool, `f` float, `d` double, `c` char, `uc` unsigned char, `e` enum, `t` struct/value object. Compose `p` for pointers, `a` for arrays, `sb` for stretchy buffers, and `g` for globals: `ptScene`, `atViews`, `sbtDrawables`, `gptData`. Match more specific existing conventions rather than mass-renaming.
- Minimize unnecessary globals and heap allocations. Avoid nested conditional (`?:`) expressions.
- Use `//` for ordinary comments. Preserve existing file banners, indexes, licenses, and documentation blocks. Explain invariants and reasons; avoid narrating obvious statements.
- Constants and ordinary macros use `PL_UPPER_SNAKE_CASE`. Add macros sparingly; parenthesize arguments and the entire expression where applicable, and consider repeated evaluation. Function-like wrappers that compile out logging/profiling follow the existing function-style naming.
- Use existing lowercase filenames such as `pl_renderer_ext.c`, with established platform/backend suffixes (`_win32`, `_linux`, `_macos`, `_vulkan`, `_metal`). Preserve header guards, C++ linkage wrappers, section dividers, and the file's section index.
- Keep headers' dependencies small. Prefer forward declarations when legal, but include required public value-type definitions using the repository's existing `.inl`/header pattern. Do not break a header to satisfy the wiki's standard-headers-only preference literally.

## Builds and verification

Inspect the relevant generator and CI workflow before choosing commands. `scripts/gen_build.py` generates the general builds; `scripts/gen_dev.py` handles development targets; `scripts/gen_tests.py` handles tests. Generated scripts and `out/` are ignored; edit their source generators when the generated configuration is the intended change.

For example, Windows CI generates builds, runs `src/build.bat -c test`, builds `tests/build.bat -c debug` or `release`, then runs both `out/pilot_light_c.exe` and the extension tests through `out/pilot_light.exe -a tests_c --disable_vt`. These are descriptions of the present CI path, not commands to run indiscriminately or from the wrong directory. Use the task's actual platform, available toolchain, configuration, and assets.

Run checks proportional to the change. Documentation-only edits need accurate links, source references, examples, and export layout. Mechanical C edits need an affected build. Rendering changes additionally need focused scene checks when the runtime is available. Ownership changes should exercise creation, destruction, resize, removal, reload, and feature toggles. Shader/layout changes require checking both CPU producers and shader consumers.

Avoid adding tests that merely restate a trivial implementation. Add focused checks for meaningful invariants and regressions. Identify unavailable assets, platforms, or runtime checks explicitly. Do not copy CI cleanup commands into a user's working tree.

## Contribution metadata

When a commit is requested, follow the wiki's modified Conventional Commits format: `type (optional scope): description`, using `refac` for refactoring. Allowed types are `fix`, `feat`, `build`, `ci`, `chore`, `docs`, `style`, `refac`, `perf`, `test`, and `revert`. A scope-free example is `docs: document renderer ownership`; a scoped example is `fix (renderer): clear stale fog mode flags`. Do not call a behavior fix `style`.

When a new branch is requested, the wiki lists `bug/`, `feature/`, `chore/`, `docs/`, `tests/`, `refactor/`, `build/`, `demo/`, and `exp/`, usually followed by an issue number and description. Do not invent an issue number. The no-issue form is currently ambiguous in the wiki; use an established task branch or a descriptive no-issue name when appropriate. Experimental branches are described as not intended for merging. Check current CI triggers if relying on push validation; not every documented prefix is covered.