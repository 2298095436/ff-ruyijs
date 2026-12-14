# Skymark form compatibility build

This branch starts from the accepted 0.4.5 source commit
`2da6626c1ca0c07310ada4abfb90ede398295f5f`. It keeps that package version and
the existing Python API. Identify a custom build by its full Git commit and
the SHA-256 of the installed `dist/js`, rather than by `0.4.5` alone.

The changes address browser behavior used by ordinary reservation forms:

- Default single-select options, `value`, `selectedIndex`, option selectedness,
  form reset, FormData and native submission use the same selection rules.
- Hidden inputs have no rendered box, so libraries that use dimensions and
  client rectangles to distinguish hidden fields can find them correctly.
- CSS tables can lay out consecutive direct table-cell children using an
  anonymous row, including the select controls inside those cells.

`ci/skymark_form_check.py` uses synthetic documents and a local HTTP server.
It verifies the actual submitted fields, disabled groups, multiple selections,
reset, changed options, hidden-field geometry and anonymous table rows. It
does not access the airline or contain cookies, credentials or security code.
The Linux build runs it against the installed wheel, together with the existing
runtime checks, and uploads `skymark-form-compatibility-linux` evidence.

Build this branch with the existing **Build (Linux)** workflow. Download both
the `ruyijs-linux` wheel and `skymark-form-compatibility-linux` artifacts from
the same run and record the run ID and full commit. Install the wheel in a
separate environment and verify the installed shell hash before invoking
`Context`; keep the accepted easyJet and global skill installations separate.

The build changes ordinary DOM and CSS behavior. Successful compilation and
local form checks establish runtime compatibility for those cases. They do
not establish successful airline booking, challenge completion, payment or
cancellation, and do not explain a target site's HTTP 403 response.

Response diagnostics keep independent bounded budgets for resource replies
(64), successful submissions (16), and HTTP errors (16). A resource-heavy page
therefore cannot exhaust the evidence space needed by its later form reply.
The existing opt-in directory and URL filter still apply. Captures redact
cookie and authorization response headers and never cause another request.
The form regression waits for the response document to commit, and verifies
that its one submission generated exactly one POST.

Dynamic classic scripts explicitly assigned `async=false` retain their
insertion order while their fetches proceed concurrently. Default async
scripts keep completion order. An earlier load error releases the next
ordered script; a new document clears the old document's pending sequence.
`ci/dynamic_script_order_check.py` verifies these rules using synthetic local
dependencies without using third-party application or security scripts.

## Distinguishing a response from a new document

Read `before = ctx.document_generation()` before an in-page navigation.
While advancing the event loop, a completed network log entry can refer to
a document that is not yet visible. A changed generation means a new top-level
document has started parsing. Check the response status, destination and
required controls before accepting it. Never resubmit a form to poll its state.

The read-only counter starts at zero in each Context. Host loads count, even
for the same address. Child frames, fragment changes and responses without a
document (204, 205) do not count. Error documents count but are not successes.
`ci/document_generation_check.py` tests these distinctions on localhost, with
identical titles and URLs on both sides of the submission.

For a manual Linux build on a `fix/skymark-*` branch the wheel omits the
unrelated site examples. Ordinary release builds retain them. The workflow
tests the installed package with a seven-step local fixture, a 403 rejection
and a 200 interstitial lacking result controls. Both negative cases must stop
after one POST. No live site, account or payment is used.

The evidence artifact includes `ordinary-workflow-check.json` and
`runtime-sha256.txt`. Compare the installed executable to `_runtime/dist/js`
in that manifest. The earlier `dist/js` value is for the native artifact before
debug stripping and RUNPATH relocation by `tools/bundle_linux.py`.
