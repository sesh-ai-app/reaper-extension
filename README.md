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
