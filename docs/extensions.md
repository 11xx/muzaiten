# Extensions

An extension can add a music catalogue or an action to muzaiten. Each
runs as a separate program with your permissions. Only install one you
trust. The approvals in muzaiten control what it can request from the
player. It can still read files and use the network on its own.

## Install and enable an extension

Open **Extensions > Manage extensions**. Use **Install...** or **Manage >
Install from path or URL...**. For a signed archive, keep the publisher's
metadata beside it. Check a new publisher's key fingerprint against one
you obtained independently before accepting it.

Select the extension and choose **Manage > Enable**. Review the access it
requests. A helper can stay stopped until you use it. If a feature needs
additional access, choose **Manage > Grant capabilities...**. New grants
take effect the next time the helper starts. **Manage > Preferences...**
appears for extensions that offer settings.

## Check who published an extension

Select an extension to see its verification next to its name:

- **Signed, managed**: muzaiten checked the release signature against the key
  shown under **Signing key**.
- **Unverified, managed**: muzaiten installed the archive, but no signature
  vouches for it. This also appears when installed files have changed.
- **Unverified, local**: the extension comes from files already on your
  computer.

**Publisher** starts with **First-party** for a release signed with muzaiten's
own key, **Third-party** for one signed with a key you accepted, or
**Unverified**. The name after it is what the extension calls its publisher.
It reads **Not declared** when the extension names none.
A signature shows which key signed the release. It does not make the code safe
to run.

## Sign in and choose an account

Select **Open** or **Sign in...** on the extension's page. **Manage** also
offers **Sign in...** or **Re-sign in...**. Check the extension and account
named in the prompt. If a browser opens, finish there and check the status
back in muzaiten.

Open **Extensions > Extensions catalogue** to browse. An extension can
offer its own radio and [service playlists](playlists.md#playlists-from-extensions).
A saved song may still require a subscription, network access and the
account that supplied it.

Use **Manage > Accounts & retired** with the count beside it to check
the connections. Each **Remove connection** action names an account.
Check the label and identifier before choosing one. Removal retires that
connection and schedules its stored credentials for deletion. Outstanding
reports stay associated with the original account.

## Interrupted playback

If an extension closes its local stream before sending the whole song,
muzaiten can detect the interruption while it still has audio buffered.
Whether playback can resume depends on the extension and the recording.

## Credential storage

The desktop keyring is the default. Session memory forgets credentials
when the player exits. For a passphrase vault, expand **Vault options**
under **Credential storage** to use **Create Vault**, **Unlock Vault** or
**Lock Vault**. Keep the passphrase safe. A copy of the vault at another
profile location requires fresh sign-in.

Changing the storage choice leaves existing credentials where they are.
**Manage > Copy credentials...** copies them for a connected extension.
Keyring originals can remain after a transfer.

## Pending reports

A report records a playback event. An acknowledgement means the helper
received it. The service may still be processing the play. These reports
are separate from [scrobbles](umber.md#history).

- **Retry** uses the same destination when available.
- **Hide warning** keeps the reports. Disabling an extension also keeps them.
- **Discard...** stops local retries for the whole group, including hidden
  reports. Check the account and count before confirming.

## Managed releases

**Manage > Approve local changes** accepts changes to files already on
your computer. Review their source first. An extension asks for this when
its manifest, its program or a script it is started with changes. Its logs
and saved settings can normally change freely, unless they are marked as
executable. **Manage > Check for updates** looks for a new release.

**Check GitHub Releases for extension updates** enables periodic online
checks. To let a signed release install when the extension is idle,
turn on **Automatically install signed updates when idle** for that
extension too. Both options start off. A publisher key change or new
permissions can require your approval. Optional access you already
declined stays off and does not hold an update.

If the helper won't start, check its status and required player version.
For diagnostics see the [command line](cli.md#extensions).
To write one, start with [a first extension](internals/first-extension.md).
The [extension protocol](internals/extension-protocol.md) is the full
reference and covers publishing.
