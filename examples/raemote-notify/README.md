# raemote-notify

Turn-end Raemote push notification plugin for Soloua.

It notifies your phone through the local Raemote webhook when a main-agent
turn ends (subagent child turns are ignored) and makes the tap target open the
`soloua` catalog app in Raemote at the active session, so unlocking the phone
lands on the waiting conversation in `soloua-web`.

## Build and install

From this directory (or adjust paths):

```sh
mkdir -p ~/.config/soloua/plugins
cc -shared -fPIC -I../.. $(pkg-config --cflags json-c) \
   -o ~/.config/soloua/plugins/raemote-notify.so \
   raemote-notify.c $(pkg-config --libs json-c) -lcurl
```

On macOS use `-dynamiclib` instead of `-shared` and place the result in
`~/.config/soloua/plugins/raemote-notify.so` or `.dylib`.

The webhook URL and bearer token are read from the `[webhook]` section of
`~/.raemote/config.toml` (override the file with `SOLOUA_RAEMOTE_CONFIG`).
Notifications are skipped when the webhook is disabled or has no token.
`raemote-notify` is a separate example and does not replace `bark-notify`.

## Config

Optional plugin options come from `$SOLOUA_RAEMOTE_NOTIFY_CONFIG` or
`~/.config/soloua/raemote-notify.json`:

```json
{
  "enabled": true,
  "minRunSeconds": 8,
  "app": "soloua",
  "device": "",
  "showProject": true
}
```

- `enabled`: send notifications (default `true`).
- `minRunSeconds`: skip turns shorter than this (default `8`).
- `app`: Raemote catalog app opened on tap (default `soloua`).
- `device`: send only to one Raemote device (default: all push devices).
- `showProject`: prefix the title with the workspace directory name (default `true`).

The notification tap target is a `soloua-web` deep link,
`/?workspace=<cwd>&session=<session_id>`, which opens or focuses that session
when the browser UI loads.
