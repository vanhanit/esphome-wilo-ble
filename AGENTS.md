# Instructions for AI agents

## Commits

- Use [Conventional Commits](https://www.conventionalcommits.org/): `type(scope): description`.
- Keep commits atomic: one logical change each, which builds and passes the tests on its own.
- Keep the description short.
- Explain why the change was made, not how. The diff already shows how.
- Do not word wrap. Write each paragraph of a commit body on one line.
- Commit and push often, so no finding is lost.

## Reverse engineering

- `resources/` holds the vendor app. It is copyrighted: never commit it or large extracts from it. Document findings in your own words.
- Record protocol findings in `docs/PROTOCOL.md`. Say where each one comes from (static analysis, public capture or own device) and mark what is not verified on hardware.
- The PIN shown on the pump must always come from the user. Never guess, retry or bypass it.

## Checks

Run the host tests before committing code:

```bash
cmake -S tests -B build && cmake --build build -j && ctest --test-dir build --output-on-failure
```
