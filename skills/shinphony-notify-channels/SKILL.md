---
name: shinphony-notify-channels
description: Configure and verify local notification channels with the Shinphony Hook CLI for agent events and manual notifications.
---

# Shinphony local notification channels

Use an installed Shinphony Hook binary that supports `channel`. The skill is
available from `shinphony-hook channel skill` for agents that cannot access the
source repository. The service
sends selected notification text to the chosen third-party service in plaintext.
Confirm the provider, routing mode, categories, and whether the user wants to
share notification titles, bodies, host and project names before enabling a channel.

## Choose routing

- `always` sends matching alerts locally alongside any paired phone delivery.
- `fallback_on_429` sends a matching alert when the relay confirms the Free daily
  limit. An explicit `--fallback-triggers free_daily_limit,rate_limited` also
  sends on burst limits, where the phone may later receive a retry.
- `only` suppresses relay events matching the configured categories, even
  silent events that the channel itself skips. Inventory traffic and
  nonmatching events can still use the relay.
- `shinphony-hook channel relay off` disables all official notification and
  inventory egress for the host. This persists even if the channel file is
  removed. Explicitly enable it again with `channel relay on`.

Default categories are attention, failed and completed. Quiet hours
(`--quiet-hours 23:00-08:00 --timezone UTC`) and `--include-silent` control
local delivery. A suppressed or failed local alert stays suppressed from the
relay in an only route.

## Credentials

Never accept a credential in chat, read or print the channel file, run an
environment dump, or put a secret in an argument, shell history, transcript,
or log. A webhook URL itself is a credential. Have the user run commands with
`--prompt-secret FIELD` in their own terminal. The prompt uses masked input.
Alternatively, use `--secret-env FIELD=VARIABLE_NAME` referencing an
environment variable that the user has configured privately.

LaunchAgent, systemd and Windows scheduled services may have a different
environment from the interactive shell. A direct test cannot verify service
environment inheritance. Use masked prompts if it is impractical to provision
the environment securely for the service.

The CLI stores the configuration in its private state directory. The user can
locate it with `shinphony-hook channel path`. Share only the redacted output
of `shinphony-hook channel list`.

## Configure a provider

These commands prompt for credentials in the user's terminal. The user should
perform them themselves. Choose unique short names and the desired routing
mode.

```sh
shinphony-hook channel add telegram --type telegram --mode fallback_on_429 --prompt-secret botToken --prompt-secret chatId
shinphony-hook channel add bark --type bark --mode only --prompt-secret deviceKey
shinphony-hook channel add ntfy --type ntfy --mode only --prompt-secret topic
shinphony-hook channel add discord --type discord --mode always --prompt-secret url
shinphony-hook channel add slack --type slack --mode always --prompt-secret url
shinphony-hook channel add pushover --type pushover --mode always --prompt-secret appToken --prompt-secret userKey
shinphony-hook channel add webhook --type webhook --mode only --prompt-secret url --prompt-secret secret
```

For a custom Bark or ntfy server add `--prompt-secret serverUrl`. For a
private ntfy topic with authentication add `--prompt-secret token`. For
Telegram topics add `--topic-id NUMBER`. A custom webhook header can use
`--secret-env header:X-Custom-Auth=SHINPHONY_HEADER`.
For example, reference a privately set environment variable with
`--secret-env botToken=SHINPHONY_BOT_TOKEN` (the file stores an
`env:SHINPHONY_BOT_TOKEN` reference, never the resolved value).

HTTPS is the default. Only opt into `--allow-insecure-http` for a trusted
private or mesh-network service. Link-local and metadata addresses are blocked.
The optional webhook signature is HMAC-SHA256 over the exact JSON body in
`X-Shinphony-Signature-256`. Receivers should verify it and deduplicate on
`X-Shinphony-Event-Id`.

## Configure agents without a paired phone

```sh
shinphony-hook setup --local-only auto
```

This disables the official relay, ensures the service is running, and requests
setup for the detected agents. Replace `auto` with `claude`, `codex`, `dsh`
or `agy` for a single agent. Check the returned setup job with
`shinphony-hook setup-status JOB_ID`. Follow the agent's native hook review
and restart when needed. Pi and other agents can invoke the manual CLI from
their own integration.

## Verify and maintain

Ask the user before sending a synthetic test message to a real destination.
Use `shinphony-hook channel test NAME` to test in the running daemon. Success
is `channel_sent`. If the service is unavailable, diagnose or start it.
Only use `shinphony-hook channel test NAME --direct` as an explicit offline
shell test. Never retry a failed daemon request directly without user intent.

If the provider rejects the request, check the user-supplied configuration
privately and use `channel update NAME --prompt-secret FIELD` to rotate a
credential. A `channel_missing_env` result means a configured variable is
missing from the sending process. Use `channel remove NAME` to remove a
channel. Verify local delivery with a synthetic message:

```sh
shinphony-hook notify --strict "Channel setup verified"
```

Strict delivery succeeds when at least one configured destination accepts the
event. A queued event alone is not a delivery confirmation. Local deduplication
and recent status are bounded in memory, and provider delivery is best effort.
