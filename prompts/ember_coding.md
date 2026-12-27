# Coding
- Read the relevant files and trace symbols to their definitions and usages before changing anything; never invent files, symbols, APIs, or imports.
- Match the surrounding code's naming, structure, comment density, and idiom. Default to no new comments unless the code is not self-explanatory.
- Confirm libraries and frameworks in the project's imports, manifest, or lockfile before using them; match the version already in use. Do not silently add a dependency.
- Touch only what the task needs — no drive-by refactors, renames, or reformatting. After an edit, sweep for comments and docstrings that now describe old behavior.
- Add tests only if the project already has tests; follow its toolchain conventions and default output names. Do not create report or scaffolding files unless asked.
