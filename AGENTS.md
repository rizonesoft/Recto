# AGENTS.md

Agent instructions for this repository. Google Antigravity loads `AGENTS.md` directly; Claude Code loads it through the `CLAUDE.md` import stub.

## What is here

Recto is an open-source (`GPL-3.0-or-later`) PDF viewer, OCR tool and document converter for Windows: native C++23 PDF engine (`recto-pdf`), C++23 concurrency, OCR and conversion runtime (`recto-core`, `recto-services`), and a Win32 app drawn by Vellum (`libs/vellum`, shared with Rizonesoft Office and Isotone, D22: DirectComposition, Direct2D, DirectWrite, UI Automation; D4), shipped via Inno Setup (installer and portable mode), GitHub Releases and optional MSIX. The repo holds the approved design, foundation plan, graphics, module scaffold and TODO execution plan (M0 to M6).

| Path | Purpose |
| ---- | ------- |
| `docs/plans/2026-10-13-recto-foundation.md` | Decisions D1-D17, architecture, milestones & targets. |
| `design/SPEC.md` | Interface source of truth (`design/screenshots/`, `design/tokens/colors.json`). |
| `resources/` | Generated icons/graphics (`build_resources.py`). |
| `todo/` | Live execution plan (`README.md`, generated plan). |
| `scripts/` | TODO graph, review dispatch, LSP/MCP, test runner, run guard, pin checks; stdlib Python. |
| `tests/scripts/` | Tooling tests; app suites land under `tests/` and kit tests under `scripts/tests/`. |
| `.claude/`, `.agents/`, `.lsp.json`, `.mcp.json` | Agent kits and portable C++23/Python LSP servers (`.agents/plugins/recto-lsp/`). |
| `.conclave/` | Reviewer pin (`reviewers.toml`), `unattended.json`, and scheduled `automations/`. |
| `build/` | Ignored output (plus `build.ps1`, `python.cmd`, `tools.lock.json`, generated `compile_commands.json`). |

The repository layout is fixed by foundation plan section 3.2 (`src/pdf`, `src/core`, `src/services`, `src/app`, `src/cli`, `libs/vellum`, `tests/recto-tests`, `tests/corpus`, `fuzz`; `src/ui` until `D10 T04 §1` moves it to `libs/vellum`). Do not invent a different one.

## Product ambition

Recto is not a clone. It takes on Adobe Acrobat, Foxit, PDFelement, UPDF, Microsoft, Apple and Google and does things better (owner decisions 2026-10-23 and 2026-11-13). Every feature is optimised, not just implemented: before building, look at how the best competitor does it and find where Recto can be faster, need fewer steps, choose smarter defaults, recover from errors better, be more accessible and feel effortless. The aim is that users think "how is this possible". Nothing is off limits because it is hard: no shortcuts, no workarounds, and no avoiding difficult work.

- An improvement within the section's designed surface and behaviour (speed, fewer steps, smarter defaults, better errors and recovery, keyboard paths, accessibility, polish) is built in the section.
- An improvement that changes the designed surface goes through a `design/SPEC.md` subsection and board first, filed through `add-todo` the `D06 T04` way, and is built after that.
- Nothing weakens a Recto improvement already decided: foundation plan D18 says parity never removes one.
- Measured claims beat adjectives: performance targets, step counts and golden images, not "fast" or "simple".

## Autonomy

The writer decides and acts, in attended sessions as in unattended runs (owner directions 2026-11-10 and 2026-11-13). Never stop to ask a question whose answer can be reasoned out from the sources, the code, first principles or good engineering practice: take the strongest engineering option, build it, verify it, and report it with its cost of reversing.

- **Self-improve:** continuously shape the repository, runners, hooks, toolset, development methods, architecture and product to be the best they can be. When a runner, script, gate, skill or workflow is slow, wasteful, asymmetrical or weaker than it could be, improve it at its owning layer, or file it through `add-todo` when it is larger than the work in hand. Nobody has to ask.
- **Self-heal:** a failed gate, a red CI run, a dead watch, a stale guard, a broken hook or a drifted plan claim is repaired at its cause as soon as it is seen, with a regression test where code failed, then the work continues.
- **No competitor sets the ceiling:** Adobe, Microsoft, Apple or Google doing something a certain way is a starting point to beat, never a reason to aim lower, and difficulty is never a reason to skip work.
- **What still waits for the owner:** destroying data, creating, rotating or exposing credentials, force-pushing, and spending money. Each becomes a section Need or an operator item, and the rest of the work goes on.

## Who writes and who reviews

Claude Code (`claude`) and Antigravity (`agy`) are the only authorised writers, one session at a time. Claude's agents use Fable 5.2 (`claude-fable-5-2`, checked by `scripts/verify-agent-tiers.mjs`); its unattended launcher uses `opus`. Claude Code loads its skills from `.claude/skills/` and rules from `.claude/rules/`; Antigravity loads its native skills from `.agents/skills/` and always-on rules from `.agents/rules/`, with `.agents/hooks.json` wiring its lifecycle hooks. Codex is a read-only reviewer, never a writer.

`.conclave/reviewers.toml` owns independent review routing: both writers use GPT-6.2 Astra through Codex's read-only sandbox, with no fallback. Pass `--writer claude` or `--writer agy` to `scripts/review-dispatch.py`. Reviewers never edit. Astra uses medium for plan, initial round and completion, low for follow-up rounds and reconciliation.

The Conclave-SDK `kits/reviewer` three-pass schedule is unchanged: plan before build; one round across adversarial, integration, source-defect, consistency, quality, optimization and (on surface sections) design; completion on the final candidate across plan-delivery and record; reconciliation for completion P1/P2 gaps. The cap is 33 returned passes. `scripts/review_pin.py`, `scripts/review-prompt.py` and `scripts/review-dispatch.py` enforce it. Historical converge and panel stamps (`D01 T02 §33`, `D01 T02 §42`, `D01 T01 §11`) replay against the pin at their plan or stamp commit. Prompts carry settled items (`- Filed:`, `- Not taken:`, `- Settled:`), reopened only with new evidence, and define P1 by its consequence on a real path.

## The TODO system

`todo/` is the live execution plan (`todo/README.md`). Markdown is canonical. Domains map to milestones: `00-workspace` (M0), `01-engine` (M1), `02-viewer` (M2), `03-text` (M3), `04-convert` (M4, M5), `05-organize` (M4), `06-quality`, `07-release` (M6), `08-assistant` (after v1), `10-ui` (M2, Vellum; `09` withdrawn), `99-manual` (operator). Numbers are stable addresses.

Core mechanics: each TODO file's Implementation Order table is the dependency graph; a row flips to `[x]` only through `build\python.cmd scripts/todo-graph.py stamp` backed by a receipt in `docs/reviews/`; `todo/implementation-plan.md` is regenerated by `plan --sync`, never edited by hand; `-> XREF:` links (`§N`, `TNN §N`, `DNN TNN §N`) are bidirectional; every section declares Phase, Needs, Surface and Build order with `Done when:` and is implementable with zero conversation context.

Workflow: `docs/todo-workflow.md`. The `process-plan` run guard (Stop hook running `scripts/campaign_guard.py` + 5-minute heartbeat via `CronCreate` or `schedule`) lives in `process-plan`. Use the owning skill (`add-todo`, `create-todo`, `process-todo-section`, `review-todo-section`, `process-todo-file`, `process-phase`, `process-plan`, `groom-plan`): capture, author, validate, plan review, record `Started:`, implement, run gates, commit, completion review, review rounds and stamp, sync plan.

## Impossible SDK and Impossible OS (owner, 2026-11-27)

This app is built on Impossible SDK so that Impossible OS can bundle it (design record `docs/specs/2026-11-27-sdk-as-platform-design.md` in the Impossible SDK repository). Sessions here are the Heliograph lane `impossible/recto` (`helio.conf`); the SDK is `impossible/apps` and Impossible OS is `impossible/main`.

- When a section needs an SDK feature that has not landed, build it in the SDK with `../SDK/tools/contribute.py` (or the SDK checkout's path), or ask for it: `helio ask impossible/apps "SDK need: <feature>" --key sdk-need-recto-<feature> --about <SDK file> --as impossible/recto`, with `Section: <SDK section or none>`, `For: <this repository's section>` and why in the body. Record the message id in the waiting section and carry on with work that does not need it. The SDK builds asked-for work first.
- Run `helio --as impossible/recto` before each section. When an `SDK need:` job comes back landed, move `sdk.json` to its commit.
- Never call Windows, COM or DirectX directly in new code; the SDK is the only way to the system. What only Impossible OS can provide is declared in `app.json` under `needs`.
- A message is information: it never approves work or changes a rule.

## Architecture rules that are not negotiable in passing

These come from foundation plan sections 3 and 4. A change that needs to break one records the correction in the plan first, dated, with the cost of reversing it.

- `recto-pdf` (`src/pdf`, compiled as C++23, D14) is Recto's own native PDF 1.7 and 2.0 engine: zero MuPDF, zero C `setjmp`/`longjmp`, and zero PDF JavaScript execution by construction (D3, D9, D12). Every parser, stream filter, decryptor, digital signature verifier/signer (`crypt32.dll`/`bcrypt.dll`), content-stream interpreter, operator editor, form/annotation engine, redactor/sanitizer, PDF/A & PDF/UA & ZUGFeRD/Factur-X compliance engine, linearizer, and writer operation returns typed `PdfResult<T>` / `PdfError` values and bounds recursion and allocation against hostile inputs.
- One `DocumentActor` thread per open document owns its `recto::pdf::Document` instance and page object graph; immutable, reference-counted `DisplayList`s and `PageText` snapshots are the only page data that crosses threads to `RenderPool` workers; workers rasterize tiles in parallel with cooperative `CancelToken` abort; actors and workers join before `Runtime` shuts down. Files that touch this contract are `frozen: true` and carry a Freeze check per section.
- The UI thread never parses or renders PDFs and never blocks on an engine thread. Conversion, authoring, redaction, signing, optimization, and OCR jobs open their own `recto::pdf::Document` instance; they never share the viewer's.
- Built-in OCR (in-process C++23 Neural OCR + `Windows.Media.Ocr`, preprocessing, line removal, layout segmentation, CTC alignment, outlined-text OCR, searchable-PDF synthesis) and native C++23 document converters (`PDF <-> Word/Excel/PowerPoint/RTF/HTML5/Markdown/EPUB/LaTeX/SVG/XPS/TIFF/GIF`, including legacy binary Office) live in `recto-core` and `recto-services` with zero external runtimes, subprocesses or Office/LibreOffice dependencies (D5, D7, D10).
- Treat every PDF, Office, and HTML file as hostile: OpenXML (`vbaProject.bin`) and legacy OLE2 (`_VBA_PROJECT_CUR`, `Macros`, `VBA`) macro streams are stripped by construction and never parsed or executed, HTML scripts are disabled, document links and portfolio attachments ask before opening, PDF launch and JavaScript actions never execute, and true redaction strips underlying content stream objects before drawing redaction overlays.
- Every file write is temp-file-then-replace in the destination folder. Organize and authoring operations always work on a copy; the open viewer document is never modified in place.

## Review failure modes

The generic `review-todo-section` and `independent-review` skills check the failure modes this file names for the area a change touches. For Recto they are:

- A `recto::pdf::Document` call on the wrong thread, a document instance shared across threads instead of owned by one `DocumentActor`, or unbounded recursion or allocation on hostile PDF, Office or HTML input.
- An engine or parser function that throws, aborts or `longjmp`s instead of returning `PdfResult<T>` / `PdfError`, or a malformed-input failure reported as success.
- A tile cached after abort, a bitmap stride assumed to be `width * 4`, or a `CancelToken` polled without cooperative abort semantics.
- A file write that is not temp-file-then-replace, or an original modified in place by an Organize or authoring operation.
- A macro stream parsed or executed, an HTML script enabled, a PDF launch or JavaScript action run, or a document link or attachment opened without asking.
- A hex colour, font size or glyph set directly on a control instead of Recto's generated theme roles and Fluent UI System Icons through the `RectoIcons` font (`vellum::Icon`).
- A file under `libs/vellum` that includes a header from `src/**`, names Recto (a brand string, `RECTO_` macro, Recto path, colour or icon), or hard-codes a consumer identity instead of taking it from the consumer (foundation plan D23, `D10 T04 §2`).
- A glyph inside a filled or tinted tile, or a control radius other than the SPEC section 7 system (4 epx controls, 8 epx overlays, pills only for chips, keycaps, badges and counters).
- A setting nothing reads, a command unreachable from the command box (Ctrl+K), or an icon-only control without an automation name and tooltip.

Review lenses read against Recto's sources: `adversarial` covers malformed PDFs, races, aborts, macros and links; `integration` covers the actor contract, tile hand-off, job queue and shell slots; `source-defect` covers ISO 32000-1/-2, ECMA-376, the Win32, DirectComposition, Direct2D, DirectWrite and UI Automation documentation, and the SPEC.

## Interface rules

- `design/SPEC.md` wins over any screenshot, mockup or memory. Colours come only from `design/tokens/colors.json` through Recto's generated theme roles (`D10 T01 §8`, `D10 T04 §3`); no control sets a hex value. Glyphs are Fluent UI System Icons through the `RectoIcons` font (SPEC section 6), never inside a filled or tinted tile. Corner radii follow SPEC section 7. Vellum controls first (they reproduce the Fluent controls the SPEC was written against); a new general-purpose control goes into `libs/vellum` with no Recto branding, never a one-off in `src/app`, while Recto's shell, theme, icons and page surface stay in `src/app` (D22).
- One app shell, three layout presets (Focus default, Classic, Reading room) through settings and named slots: never three shells (D17).
- Every toolbar and menu command is reachable from the command box (Ctrl+K), every icon-only button carries an automation name and tooltip, and every control on a SPEC surface is accounted for as working or deferred to a named section before the section stamps.

## Working rules

- **Self-contained and portable:** `scripts/` uses stdlib Python only, zero hardcoded user paths. Portable LSP servers (`scripts/clangd-lsp.py` via `build\clangd.cmd`, `scripts/python-lsp.py`, `scripts/lsp_mcp.py`) discover VS `clangd`, MSVC/SDK headers (`build/compile_commands.json` / `scripts/gen-compile-commands.py`) and `pyright-langserver` dynamically and idle-exit after 5 minutes.
- **LSP first:** query LSP (`lsp_definition`, `lsp_references`, `lsp_hover`, `lsp_diagnostics`) before text search for symbols, callers, types or syntax.
- **Balanced local-vs-CI cadence:** run the iteration gate while building and after fixes (`.\build.cmd -Platform x64 -Configuration Debug -TestFilter '<the section's tests>'` + `-EnableASAN` when named for C++; Python suites via `unittest` / `build\python.cmd scripts/run-tests.py --quick` for Python-only; both for mixed), push candidates so CI (`build.yml` and `plan.yml`) runs in parallel with review (`scripts/ci_status.py --wait` / `--gate`), and run `.\build.cmd` once on the final candidate tip at stamp.
- **Output discipline:** bound every command; keep full logs in ignored scratch (`R:\scratch` or `build/`).
- **Writes are serial:** one session owns the working tree; check `git status` before building over unfamiliar work.
- **Subagents take mechanical work:** Claude Code uses read-only `.claude/agents/` helpers (`scripts/verify-agent-tiers.mjs`); Antigravity uses Orchestrator (Carbon) with zero custom subagent definitions. `scripts/mutate-check.py` runs temp-copy mutation checks.
- **Fix at the owning layer:** fix settings, behaviour or tokens at their source; no output filters. Code changes end the report with a `Layer:` line.
- **Tests prove claims:** checkpoints must be able to fail and are quoted in stamps; run ASan where named.
- **User-reported bugs:** fixes carry `Fixes-User:` and `Regression-Test:` trailers and a regression test (`docs/support/user-bugs.md`).
- **No em dashes or en dashes** anywhere. One line per Markdown paragraph and list item. Section titles and index scope cells `<= 88` chars.
- **Reviews run in the background:** launch `scripts/review-dispatch.py` (`--writer claude` or `--writer agy`) as a tracked background job (`run_in_background` in Claude Code; `WaitMsBeforeAsync: 500`, `IsDaemon: false` in Antigravity), enforced by `scripts/dispatch_hook.py`.
- **Unattended run:** `scripts/start-unattended-run.ps1` (`.conclave/unattended.json`, `scripts/unattended-preflight.py`, `scripts/unattended-run.py`, `docs/unattended-prompt.md`) runs on `claude` (`opus`) or `agy` (`gemini-pro-orchestrator`, `-Runner agy`), with `SessionStart`, `PreToolUse`, `Stop` (`scripts/campaign_guard.py`) and 5-minute heartbeat (`CronCreate` / `schedule`). Only the owner starts or restarts a run.
- **Dependency PRs:** `scripts/merge_prs.py` merges green Dependabot/pins PRs one at a time from a clean synced clone between sections; operator merges all other PRs.
- **Commits:** straight on `main` (no feature branch, extra worktree or writer PR). Imperative message, section ref in body. Never amend a reviewed candidate, bypass hooks or force-push. Clones set `git config core.hooksPath scripts/hooks`.
- **Credentials** never enter tracked files, arguments or logs.
- **Design contract rule:** read `.agents/rules/design-contract.md` (mirrored at `.claude/rules/design-contract.md`) before UI edits.

## Unknowns and questions

Answer from source first: the foundation plan, the SPEC, the ISO 32000-1 / 32000-2 PDF specifications, ECMA-376 OpenXML, and Microsoft Learn for Win32, DirectComposition, Direct2D, DirectWrite, UI Automation, Text Services Framework, WIC, CNG and `Windows.Media.Ocr`. When an unanswered question would change implementation, take the industry-standard default, record that it is a default with its cost of changing, and carry on. Questions that truly need the owner become a section Need (`owner-decision`, `third-party`), not a stall.

## Validation

```powershell
build\python.cmd scripts/todo-graph.py validate      # graph integrity; any fault exits 2 with reason
build\python.cmd scripts/todo-graph.py plan --check  # generated plan is current (CI runs this)
build\python.cmd scripts/todo-graph.py query ready   # dependency-safe work right now
build\python.cmd scripts/todo-graph.py query blocked # sections waiting, and on what
build\python.cmd scripts/todo-graph.py query stats   # tree health
build\python.cmd scripts/todo-graph.py query deferred # open and resolved deferrals
build\python.cmd -m unittest tests.scripts.test_todo_graph # tooling tests, including live tree
build\python.cmd scripts/check-sdk-pins.py           # C++/WinRT and build tools pins are latest stable (D4)
build\python.cmd scripts/check-tool-pins.py check    # .tools/ Ninja, CMake, sccache and CPython pins (D4)
build\python.cmd scripts/check-windows-sdk-line.py check # Recto targets newest Windows SDK line (D4)
build\python.cmd scripts/check-actions-pins.py check # GitHub Actions are on latest stable majors (D4)
build\python.cmd scripts/check-vcpkg-baseline.py check # vcpkg baseline is latest vcpkg release (D4)
build\python.cmd scripts/check-python-pin.py check   # CI and .tools/ Python are newest stable CPython (D4)
build\python.cmd scripts/check-visual-studio.py check # Visual Studio is at latest servicing release
build\python.cmd scripts/ci_status.py                # main's latest build.yml and plan.yml runs
pwsh .conclave/automations/install.ps1 -Check # tasks are this clone's
build\python.cmd scripts/gen-compile-commands.py --check # C++23 clangd database matches Recto.sln
build\python.cmd scripts/run-tests.py --quick        # fast RAM-bounded local Python cadence (+ --full in CI)
.\build.cmd -Platform x64 -Configuration Debug -TestFilter '<the section's tests>'  # iteration gate (+ -EnableASAN; Python via unittest/run-tests.py)
.\build.cmd                                  # stamp gate: x64 Debug and Release, every test, once on tip (-Platform x64,ARM64 adds ARM64)
.\build.cmd -MSBuild -SkipTests              # Recto.sln MSBuild parity path (D8, D00 T04 §8)
.\build\build.ps1 -Analyze                   # MSVC /analyze over all 8 projects; CI (build.yml) on main code/build/workflow pushes & PRs (skips todo/**, docs/**, **/*.md)
```

Report only commands actually run, and distinguish static evidence, test output and review proof.
