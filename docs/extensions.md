# Extensions

Extensions add optional actions and media sources through separately shipped
helper programs. Muzaiten works with none installed. Each helper uses the
[versioned extension protocol](extension-protocol.md); it does not share a
native C++ ABI or receive widget or database pointers.

## Enablement

Open **Extensions → Manage extensions…** to inspect discovered helpers and
their actions, granted capabilities, readiness, connections and reporting
backlog. Extensions start
disabled. Enabling one approves the current manifest and executable
fingerprints. A changed manifest or executable needs approval again. An enabled
helper starts on demand when one of its actions is invoked, so its actions
remain listed while it is stopped or starting. Startup reads manifest
descriptors and checks existing approvals in the background. An early catalogue
request waits for its stored approval to verify. The host assigns track
ownership and reads account metadata only after it verifies approvals and
loads saved connections. Each launch rechecks the executable and manifest against the approved fingerprint.

**Needs an update** means the helper requires a protocol or host feature this
installation cannot provide. The manager and `muzaiten extensions status`
show which requirement failed. Install a compatible extension release, then
approve the changed manifest through the update flow. An unavailable optional
feature leaves the helper usable. Compatibility depends on the protocol and
required features.

The YouTube Music manifest uses `protocol_versions: [1]`. Its
`requires_features` should include `stream-transport` and `services` for
stream handles and service routing. Its `optional_features` should include
`streaming-capacity` and `prefetch` when ordinary playback works with default
stream limits and on-demand openings.

An enabled helper runs as the current user without a sandbox. Capability
grants restrict the protocol operations the host accepts; they do not restrict
the helper's operating-system permissions. Install only helpers you trust.
Choose **Grant capability…** to approve a supported optional capability.
The new grant takes effect on a fresh helper session. Approve changed files
with the update button or `muzaiten extensions update`. Both preserve the
account and its stored credentials. The update retains optional grants still
requested by the helper. Use `--grant` to approve additional optional capabilities.

The same controls are available through the running instance:

```sh
muzaiten extensions list
muzaiten extensions status example.provider
muzaiten extensions enable example.provider --grant connections --grant work.status
muzaiten extensions update example.provider
muzaiten extensions connect example.provider
muzaiten extensions invoke example.provider favorites
muzaiten extensions disable example.provider
```

If reports remain pending, disabling needs an explicit acknowledgement:

```sh
muzaiten extensions disable example.provider --acknowledge-backlog
```

Acknowledgement permits disabling; it does not delete the backlog. Listing
and status inspection do not start helpers.

A helper that reports an expired or missing sign-in through a request shows
**Needs sign-in**. Status includes pending credential cleanup. After a
connection retires, the host deletes its registered slots from their recorded
backends. Startup resumes pending deletions and checks older retired
connections using available manifest slot names. A historical slot whose name
and manifest are unavailable remains unidentified. Unlocking the vault retries
pending cleanup.

## Managed releases

Install a release from its archive and detached signature. The matching metadata
must be beside the archive as `<archive>.json`. The first third-party install
asks for the publisher's full fingerprint. Compare it with the one supplied
by the publisher and repeat the command with `--confirm-key FINGERPRINT`.
A newly installed extension starts disabled. Review its capabilities in the
manager before enabling it.

```sh
muzaiten extensions install example.provider-x86_64.tar --signature example.provider-x86_64.tar.json.sig
muzaiten extensions install example.provider-x86_64.tar --signature example.provider-x86_64.tar.json.sig --adopt-local
muzaiten extensions check-updates example.provider --json
muzaiten extensions install-update example.provider
```

**First-party** releases authenticate with the operator's compiled Ed25519 key.
**Third-party** releases pin the approved publisher's key. **Unverified**
releases require a local archive and `--confirm-unsigned` for every install.
Only signed, managed extensions with a release repository can be checked or
updated remotely. A descriptor found in a local or system discovery directory
is shown as locally managed.

**Check GitHub Releases for extension updates** in the manager enables a check
at launch and then every 23 to 25 hours. It is off by default. Checking reports
the available version. A release requiring a newer host shows **Update Muzaiten
to ≥ X first**. Installing a signed update uses the account-preserving approval
operation. Extension updates affect the helper only.

On an extension’s page, **Automatically install signed updates when idle**
opts that extension in. This setting defaults to off and requires a verified
first-party or pinned third-party release with an update channel. While online
checks are enabled, a compatible release signed by the trusted key can replace
an approved helper once playback and media resolution for that helper are idle.
A helper that needs a compatibility update triggers a release check.

New required or optional capabilities outside the current grants need explicit
review. The extension page shows them before installation. A changed publisher
key requires fingerprint confirmation. A minimum-host-version hold stays
visible until the required host version is available.

Activating an upgrade for an already-enabled managed extension runs a two-stage
gate for both automatic and manual (`install-update` and local `install`)
updates. When the candidate manifest declares `activation_check`, Stage 1 runs
the staged helper in an isolated temporary directory with a scrubbed environment,
closed standard input, drained standard error, a 64 KiB standard output cap, and
a bounded process-group timeout before `active.json` changes. A failed,
timed-out, crashed, or malformed check leaves the active release untouched,
deletes the staged directory, and records `failed_version` and `rollback_reason`
(`self_check_<reason>`). A deferred check (exit 75 with `status: "deferred"`)
keeps the active release without recording `failed_version` so the same signed
release retries once online; manual `install` and `install-update` accept
`--allow-offline-activation` to proceed past an offline deferral after offline
checks pass.

Stage 2 keeps the previous release and approval in `active.json` probation until
the new helper completes its first `hello` handshake. A failed launch,
incompatible handshake, or ten-second launch deadline restores the previous
version and grants, including the associated sign-in and credentials. If the
application exits during this window, startup resumes the rollback. Status and
the extension page identify the failed version and reason. Future automatic
checks skip that version.

To migrate an existing locally installed extension to managed releases without
losing its saved connection or credentials, remove the local manifest file first
and run `muzaiten extensions install <archive> --signature <file> --adopt-local`.
If the managed release expands required or optional capabilities beyond the
prior local approval, installation stops in `needs-approval` for explicit review
via `muzaiten extensions update <id>`. Every launch, enablement, update, and
rollback of a managed extension also verifies the SHA-256 digests of all files
recorded in `<versionDir>/.release/metadata.json` and refuses execution if any
managed sibling file was altered or replaced with a symlink on disk.

The profile data directory contains `managed-extensions/<id>/`. An immutable
directory named for the version and a unique suffix contains each staged
release. An atomic replacement of `active.json` selects the verified files,
records the previous directory and receipt digest, the trust level and publisher fingerprint,
and retains the highest authenticated version and metadata digest. An
interrupted stage leaves the selected version in place. Each version keeps its
metadata and, for signed releases, its signature and certificate in `.release/`. Downgrades and
different metadata for an already observed version are refused.

### Publishing

Package one manifest named `<id>.extension.json` and the regular files it
uses in a source directory. Its executable must name a file within that
directory. Build one uncompressed POSIX USTAR archive per architecture. Use
the machine name reported by `uname -m`. Build a signed publisher release with the packaging tool.

```sh
tools/extension-release package/ dist/ --minimum-muzaiten 2026.12.1 \
    --trust third-party --fingerprint FINGERPRINT --public-key publisher.gpg
```

The tool writes the archive and metadata, then prints the detached signing
command. Publish the archive, metadata and signature together as GitHub Release
assets named `<id>-<architecture>.tar`, `.tar.json` and `.tar.json.sig`.
Use `--trust unsigned` for a local unverified package. Version fields contain
one to four dot-separated nonnegative integers. Each component has at most
nine digits and only zero itself has a leading zero.

The metadata is a UTF-8 JSON object. Sign its exact bytes. It declares
`format: "muzaiten-release/1"`, `id`, `version`, `architecture`,
`minimum_muzaiten`, `published` (ISO 8601 with a timezone), `sha256` (the
archive digest), `files` (relative path to lowercase SHA-256), and `trust`
(`first-party`, `third-party` or `unsigned`). Signed releases include the
full uppercase primary `fingerprint`. Third-party releases carry `public_key`,
a base64-encoded binary OpenPGP certificate. The verifier invokes `gpgv`
in a private temporary home with only the selected certificate.

The archive limit is 64 MiB, each file is at most 32 MiB, and up to 256
regular files are accepted. Metadata is limited to 256 KiB and a detached
signature or binary certificate to 32 KiB. Paths are relative ASCII names
up to 220 characters long. Components start with an alphanumeric character
or underscore and contain only letters, digits, underscore, period, plus,
or hyphen. Directories are implicit. Link, device, compressed and extended
header entries are refused. Every file digest is checked before extraction.
Installed files are private to the profile owner. The declared helper receives
execute permission.

The first-party public key slot is `FIRST_PARTY_KEY` (base64 binary
certificate) and `FIRST_PARTY_FINGERPRINT` in
`src/extensions/release_worker.py`, embedded in the runtime. Both must
be set for first-party installs. To rotate a publisher key, the current key
signs the exact binary export of its successor. Pass that detached signature
to the packager with `--rotation-signature FILE` along with the new certificate
and fingerprint. The new key signs the metadata. A manual install requires
explicit confirmation of the successor fingerprint. A new compiled first-party
key can also ship with a Muzaiten release.

## Connections and work

**Connect** starts an approved helper so it can open a private account
association. Reopening the same binding keeps its local ID and advances its
generation. **Remove connection…** retires the association and keeps its
unresolved work visible. The CLI equivalent uses the ID and generation from
`extensions status`.

```sh
muzaiten extensions remove-connection <extension-id> <connection> <generation>
```

A connected helper can report active work, pending work, unknown upstream
outcomes and its next wake. A scheduled wake survives restart and waits while
the extension is disabled. A missing count means the helper has supplied
no value. These counts are independent of the host's undelivered-report
count.

## Catalogue destinations

The **Extensions** menu lists destinations for enabled and approved helpers
with catalogue access, including stopped helpers. Select a destination to
browse it inside Muzaiten. If a helper is stopped, opening its catalogue
starts it and resumes its retained account. Use **Accounts and activity…**
to inspect that helper’s connection and work status, or to explicitly
choose **Connect** or **Sign in…** when available. Retired accounts keep
their own pending and unknown counts.

Type a query and press **Enter** to search. Scroll toward the end of
a list to fetch more results, including when the first page fits in the
window. Opening the view, restoring its position and resizing it do not
request another page. A failed request leaves the loaded rows available.
Use **Retry** to resume. **Browse** returns to the first page. Select a result and press **Enter** to see its exact details.
**Back**, **Esc** or **Alt+Left** returns from details to the result and
then from the catalogue to the preceding Muzaiten view. On restart, Muzaiten
restores the local view and leaves the catalogue closed until you open it.

Helpers can supply an optional layout made of native headers, headings,
text, lists, grids and navigation buttons. If the layout is unavailable, the
standard view shows the checked catalogue result. With the artwork grant,
visible results, item details and headers can show verified covers for the
active account. Missing or refused artwork gets an accessible placeholder.
Catalogue buttons can open a destination, search, enqueue, play next,
play now, rate or set a preference. Queue actions require a playable
subject and the approved media capability. Rating and preference buttons
require a recording held in the selected Core catalogue for that account.
A queue change can invalidate an action awaiting input. Changing the
page or replacing, retiring or disabling the connection invalidates the
action even if its input dialog is still open.

A catalogue action is submitted by clicking its button and accepting any
text prompt. Browsing, refreshing, displaying cached results, and checking
account status are read operations.

#### Native action declarations

Use an `action` component with `action`, `label`, and an optional
`subject: {"row": N}` referring to a checked item on the same page.
A detail uses row zero. `enqueue`, `play-next`, `play-now`, `rate`, and
`prefer` require a subject. `rate` takes a `value` from 0 to 100 or JSON
null to clear. `prefer` takes `like`, `dislike`, or `clear` as its value.
`open-destination` takes a destination `id`. `search` takes a `query`.

`invoke` takes the `id` of a manifest action with a `catalogue`
declaration. The declaration fixes the `outcome` to `message`, `enqueue`,
`play-next`, or `play-now`. An optional `fields` array declares up to eight
plain-text inputs with `id`, `label` and `kind: "text"`. Each input is
single-line and limited to 1024 UTF-8 bytes. Secret fields are refused.
A queue outcome requires a subject.

A native `actions.invoke` request carries `action`, `connection`,
`generation`, `route_serial`, optional `subject`, `input`, and `outcome`.
Echo the `connection` and `generation` at the top level. Return a `kind`
equal to the declared outcome and a `binding` object echoing the action,
route serial and subject from the request. A message outcome also returns `text`. A queue outcome
uses the already checked subject. Invocation through the Extensions menu
or `muzaiten extensions invoke` uses the v1 action contract.

## Sign in

In **Extensions → Manage extensions…**, select an approved extension with
the `auth.interaction` grant and choose **Connect** if its helper is stopped
or disconnected. When **Sign in…** becomes available, select it to start a
native prompt for the current connection. The prompt identifies the
extension and connection. It may ask for confirmation, a choice, private
input, or permission to open the browser. Some services display a code to
enter in the browser. **Cancel** ends the flow. Changing the active
connection or disabling the extension closes its prompts.

Use the extension’s readiness status to see whether it has signed in.
Browser and prompt actions only report their own result to the helper.
Sign-in is available from the desktop manager. CLI status can show sign-in
availability.

## Media and reporting

An undelivered report is a playback event awaiting acknowledgement from
the extension. Acknowledgement confirms receipt by the helper. A provider's
own delivery status and the listening history scrobbler backlog are separate.
Open the warning to review the affected connection. A retired connection or
an ambiguous historical event cannot be sent to a different account.
Hiding the warning retains the reports. Retry is available for eligible
reports. Confirming discard retires the selected events without recording
a successful delivery or deleting local listening history.

Actions can display a message or add items to the playback queue. An item has
a stable extension identity and an opaque media identity. The queue stores
those identities, not a signed streaming URL. The extension resolves an item
to a short-lived source when needed. Native DSD remains a local-file feature.
Track selection and desktop controls stay responsive while a previous stream
closes; the selected track opens independently of that stream's retirement.
Helpers declare per-account streaming capacity in their manifests. The
Extensions inspector and `muzaiten --json extensions status` show the
effective lease limit, concurrent read limit, speculative resolve interval and
maximum prefetch depth. A helper can decline speculative openings without
stopping an explicit play. A sequential source stays on its original reader;
a ranged source joins cached opening bytes only after the continuation's
length and strong validator match.
The player holds encoded openings in a process-local cache. It prepares the
next extension track when the current track first renders audio and can
prefetch a restored current track once its helper is ready. The cache budget
is 32 MiB by default and is configurable with the playback profile's
`openingCacheMb` field. Playback status exposes only byte occupancy and budget.
Queue, account, lease and quality changes withdraw preparations that no longer
match the selected source.

On shared output, an eligible prepared extension track can follow the current
track on the same audio pipeline. This requires a lease valid more than
30 seconds beyond the expected boundary and, for a reporting helper, a
committed playback start. DSD, exclusive output, stop-after, repeat-one and
proposed radio or injected picks use the ordinary boundary start.
Playback timing records arming and withdrawal reasons. The successor's
`gapless-handoff` row measures the interval from the previous rendered
buffer's end to the first successor buffer in sink running-time nanoseconds.

Muzaiten records playback starts, pauses, resumes, seeks, stalls, progress and
ends with stable session, occurrence, connection and rendition identities,
plus a host-generated lease correlation when applicable. Reported rendered duration is an estimate from bounded position
advances while playing; seeks and gapless track boundaries do not add
listening time, and switching audio outputs keeps the same logical playback
session. The accounting method accompanies the events. This is not a
measurement of acoustic output or a decision that a service must count a play.

With the `lease` capability, stream leases remain live-only (never stored in
Core, History, settings, queue snapshots or the outbox). Muzaiten releases
leases on track end, stop, skip, replacement, disable or shutdown, revalidates
prepared leases before explicit service advances and active leases after long
pauses, and honors per-track rendition policies without treating album-advertised
quality as a per-track entitlement. Revocation and quality changes withdraw
service streams waiting for output or starting playback. Endpoint return and
stream recovery check the current handle before opening, even for services
without a lease grant. If the handle has expired, Muzaiten resolves it again
and resumes from the latest position you chose. You can seek while paused or
while Muzaiten waits for the replacement stream.

Under Best, a helper can grant a playable stream whose quality it cannot
verify. The track information panel, the playing queue entry's Properties
and `muzaiten status` show **Quality unverified**. Under Strict, Muzaiten
refuses that stream and releases its lease, even if the helper reports
properties matching the request.

Muzaiten commits a start to `state/extensions.sqlite` (schema 5) before opening
reportable playback. Pending reports await acknowledgement by the bound helper
or explicit discard. A hidden report remains pending. Local outbox storage
failures block admission of new reportable extension playback until storage
recovers, whereas upstream outages or helper crashes never stop active audio.
Disabling an extension ends its active playback, saves final session facts
locally, releases active leases, stops the helper, and keeps its unacknowledged
events without contacting the disabled helper while unrelated local playback
continues. Normal shutdown correlates accepted listens before closing the
outbox and performs a bounded drain for already-running ready
helpers and keeps unacknowledged rows for restart.
Selected History records completed listens independently of extension storage.
It recovers pending correlations for durably admitted reporting sessions from
its native receipts after a storage interruption.

With explicit optional capability grants (`library.read`, `library.command`,
and separately approved `library.files` for local file locators), a helper can
query accepted sources, personal ratings/preferences and owned queue
occurrences through typed paged calls, enqueue items with artwork references
and attribution, or propose candidate listing-to-recording links (which always
land as candidates and are never auto-accepted). The native queue retains
committed entries across a failed acknowledgement and preserves native edits
on retry.

Provider clients own their credentials and service-specific behavior and can
be distributed independently. Muzaiten includes no Qobuz client. Separating
the packages does not determine a service's permission to use its API.

See [state and paths](state-and-paths.md) for discovery and storage locations,
and [the asynchronous core](async-core.md) for runtime ownership.


## Credential storage

Some extensions request the optional `secrets` capability to store
credentials for their approved local connection. Review the capability when
enabling the helper or through **Grant capability…**. Sign-in prompts have a
separate permission.

In **Extensions**, **Credential storage** selects the backend for this
profile. **OS keyring** uses the desktop Secret Service. Status distinguishes
a locked keyring, denied access and an unavailable service from provider
readiness. Start or unlock the keyring through the desktop, then retry sign-in.
The keyring is checked when an approved extension requests a credential.

**Passphrase vault** stores encrypted credentials for this local profile.
Select it explicitly in **Credential storage**. Choose **Create vault…** and
confirm the passphrase, or choose **Unlock vault…** for an existing vault.
Enter 1 to 1,024 UTF-8 bytes. The input excludes NUL, carriage return and
line feed. Spaces and Unicode composition are significant. Keep the passphrase safe. A lost passphrase
leaves the vault's credentials inaccessible. **Lock vault** and quitting end
the unlock. Host scrobblers share the profile vault with extensions and use
their own slots. Changing the extension backend keeps the vault’s current
lock state and each scrobbler’s storage choice. A keyring outage leaves the
storage choice in place.

**Memory for this session** starts empty when Muzaiten opens and lasts until
you quit or choose another backend. A storage selection by itself leaves
persistent copies in their original storage.

To transfer credentials, select the active extension connection and choose
**Copy credentials…** while the source backend is selected. If the vault is
involved, unlock it first. The transfer checks each registered slot for that
connection. The result names the extension, connection ID, source backend,
and destination backend. Each slot reports a missing value, a conflict,
a verified copy, or the error that interrupted it. The destination must
be empty or already contain the same value. An interrupted copy can leave
verified or unconfirmed copies in both places. With both stores accessible,
repeat the copy and check the slot results before switching.

The copy keeps its source by default. For vault-to-keyring copies, the
explicit removal option removes a vault slot only after reading the same
bytes back from the keyring and checking that the vault slot is unchanged.
Transfers refuse the keyring's designated session collection as a
destination. Keyring sources stay in the keyring because Secret Service
cannot conditionally remove an unchanged value. Session sources stay available
until you change storage or quit. Retired, disabled and unapproved
connections are outside the transfer scope.

The vault is private application state. MZT, MHM and MLB exports carry no
vault data, passphrase or reusable key. A copied profile has its own storage
association and requires its own credentials. The queue, undelivered reports
and pending provider work remain available during storage and upstream outages.

## Extension preferences

Extensions may declare extension-global preferences in their manifest schema.
Muzaiten keeps these preferences separate from host-owned settings (such as
queue behavior, library scan exclusions, audio output, artwork budgets, and
scrobblers). Extensions that declare no preferences show no preferences
controls.

Open **Extensions -> Manage Extensions...** (`Ctrl+Shift+A`) and select an
extension in the list. When the selected extension declares preferences, choose
**Preferences** in the detail action bar (or **Manage > Preferences...**) to
open the generic preferences editor.

- **Supported field types:** boolean switches (`bool`), closed option pickers
  (`choice`, up to 24 options with IDs up to 64 bytes), bounded whole-number
  inputs with steppers (`int`, honoring optional `min`, `max`, and `step`), and
  single-line UTF-8 text fields (`text`, up to `max_length` or 256 UTF-8 bytes).
  An extension may declare at most 24 fields (keys of 1 to 48 ASCII letters,
  digits, `_`, or `-`; labels up to 80 bytes; optional descriptions up to 240
  bytes). Invalid, duplicate, or out-of-bounds values are rejected with inline
  validation feedback before saving.
- **Saving and resetting:** choose **Save** to persist edited values via the
  host, or **Reset to defaults** to restore the extension's declared defaults.
  Press **Back** or `Esc` to return to the extension overview.
- **Helper restart:** extension preferences apply when the helper starts a
  fresh session. When saved changes require a helper restart, the editor and
  extension overview display a **Restart required** notice; disable and
  re-enable the extension, or restart Muzaiten, to apply the saved values.
- **Scope and security:** preferences are extension-global rather than
  per-account, and never store credentials or secrets. Passwords, tokens, and
  cookies remain exclusively behind the sign-in flow and **Credential
  storage**.
