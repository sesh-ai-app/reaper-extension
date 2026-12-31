# Sesh AI for REAPER

The REAPER extension for [Sesh AI](https://sesh-ai.app). It adds a chat panel to REAPER and
carries out the assistant's requests in your project. MIT licensed; see [LICENSE](LICENSE).
Security reports go through [SECURITY.md](SECURITY.md).

## Configuration

The extension reads six settings once, when REAPER loads it. None of them is a secret, and no
environment's values are built into the binary or committed to this repository. Each setting
comes from the first of these that holds a non-empty value:

1. An environment variable of the same name.
2. The key of the same name in the settings file.
3. The built-in default: `openid email profile` for `SESH_AI_COGNITO_SCOPES`, and nothing for
   the other five.

A change takes effect the next time REAPER starts.

### The settings file

The file is `Sesh AI/settings.json` inside REAPER's resource path. **Options > Show REAPER
resource path in explorer/finder** opens that folder. The usual locations are:

| Platform | Settings file |
|---|---|
| macOS | `~/Library/Application Support/REAPER/Sesh AI/settings.json` |
| Windows | `%APPDATA%\REAPER\Sesh AI\settings.json` |
| Linux | `~/.config/REAPER/Sesh AI/settings.json` |

Create the `Sesh AI` folder and the file yourself. The extension only reads the file. It never
creates, changes, renames, or deletes it or its folder, and it never stores sign-in tokens in it.

The file is one JSON object with string values. Replace each placeholder with the value for the
environment you are connecting to:

```json
{
	"SESH_AI_SERVER_HOST": "server.example.com",
	"SESH_AI_COGNITO_AUTHORIZATION_ENDPOINT": "https://your-domain.auth.your-region.amazoncognito.com/oauth2/authorize",
	"SESH_AI_COGNITO_TOKEN_ENDPOINT": "https://your-domain.auth.your-region.amazoncognito.com/oauth2/token",
	"SESH_AI_COGNITO_CLIENT_ID": "your-app-client-id",
	"SESH_AI_COGNITO_REDIRECT_URI": "https://server.example.com/auth/callback",
	"SESH_AI_COGNITO_SCOPES": "openid email profile"
}
```

| Key | What it is | Rule |
|---|---|---|
| `SESH_AI_SERVER_HOST` | The Sesh AI server's host name | A bare host name: letters, digits, `-`, `.`, `_` only, with no scheme, port, or path. Must not begin or end with `.` or begin with `-` |
| `SESH_AI_COGNITO_AUTHORIZATION_ENDPOINT` | The sign-in page's authorization endpoint | Begins with `https://` |
| `SESH_AI_COGNITO_TOKEN_ENDPOINT` | The token endpoint | Begins with `https://` |
| `SESH_AI_COGNITO_CLIENT_ID` | The public app client ID | No whitespace |
| `SESH_AI_COGNITO_REDIRECT_URI` | The callback URL registered on the app client | Begins with `https://`, `http://localhost`, or `http://127.0.0.1`, with no `?` or `#` |
| `SESH_AI_COGNITO_SCOPES` | Space-separated OAuth scopes | Optional; defaults to `openid email profile` |

A key you leave out, or set to `""`, falls through to the built-in default. A file that is not a
JSON object of strings is reported as malformed, and none of its keys is used.

### When something is wrong

If any setting is missing or invalid, or the file is malformed, the extension does not sign in or
connect for the rest of that REAPER session. The chat panel shows "Sesh AI is not configured" with
the list of problems, and the extension writes one log line naming each problem and the full path
of the settings file it looked for. Neither shows a setting's value.

## Developer notes

### Inspecting the panel with Chrome DevTools

Set `SESH_AI_CEF_REMOTE_DEBUGGING_PORT` to a port from 1024 to 65535 in REAPER's environment
before starting REAPER. The panel's browser then serves Chrome's remote debugging protocol on
`127.0.0.1` at that port. It is an environment variable only: it is not a key in the settings
file, and remote debugging is off when it is unset, empty, or not a valid port.

On macOS, start REAPER from Terminal so it inherits the variable:

```sh
SESH_AI_CEF_REMOTE_DEBUGGING_PORT=9222 /Applications/REAPER.app/Contents/MacOS/REAPER
```

Open the panel, then in Chrome go to `chrome://inspect/#devices`, choose **Configure…** next to
"Discover network targets", add `localhost:9222`, and choose **inspect** under the panel's page.
The Console shows script errors and refused loads, and the Network tab shows what the page
requested.

The extension logs a warning when the panel first opens with the variable set, because anything running on the
machine can read and drive the panel's page while the port is open, including what you type into
the sign-in page. Sign-in tokens are held by the extension, not the page. Unset the variable when
you are done.
