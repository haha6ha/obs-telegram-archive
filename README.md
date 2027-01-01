# OBS stream archive → Telegram

English | [中文](README.zh-CN.md)

OBS streams to an address on your own PC. The program saves the stream as mp4 files of a size you choose, without re-encoding. As soon as a file is finished, it is uploaded to Telegram together with a contact sheet (one screenshot per minute). Once the uploaded size has been checked, the local file is deleted.

Download the compiled program from [Releases](../../releases/latest). Unzip it into a folder of its own. There is nothing to install. The program is not digitally signed, so Windows may show a warning the first time.

The interface is in English or Chinese. It follows the Windows language by default; the button at the bottom right of the window switches it and your choice is remembered.

## Requirements

- Windows 10/11
- OBS Studio
- A Telegram account. Premium is not required

## Set up config.ini

1. Sign in at https://my.telegram.org → API development tools and create an app (Platform: Desktop, leave URL empty).
2. Copy `config.example.ini` to `config.ini` (the release zip already contains `config.ini`) and fill in your `api_id` and `api_hash`, without quotes.
3. Choose where to upload:

You can also skip this and paste the link of the channel or topic into the monitor window (Upload to) later. The change applies from the next file.

| Upload to | chat | topic |
|---|---|---|
| Saved Messages | `me` | empty |
| Public channel or group | `@username` | empty |
| Private channel or group | `-100` followed by the number in the link | empty |
| Topic in a group | `-100` followed by the number in the link | topic number |

For example, for the topic link `https://t.me/c/1234567890/55`, use `chat = -1001234567890` and `topic = 55`.

Your account must be a member of the channel or group and be allowed to send videos there.

4. Choose the size in MB at which a new file starts. Set it in the monitor window (Split size), where it takes effect at once, or as `split_mb` in `config.ini`:

| Your Telegram account | Suggested size | Telegram's limit |
|---|---|---|
| Premium | `3950` | 4000 MB |
| Without Premium | `1950` | 2000 MB |

Files can only be split at a keyframe, so they end up slightly larger than this. The suggested values leave room for that. A file over Telegram's limit is not uploaded.

5. If you cannot reach Telegram directly, set `proxy` to a SOCKS5 proxy such as `127.0.0.1:7897`.

After changing the settings, exit the program (right-click the tray icon → Exit) and start it again.

## Set up OBS (Settings → Stream)

- Service: Custom
- Server: `rtmp://127.0.0.1:1935/live`
- Stream key: `obs`

You can change the port and the stream key in the monitor window (Stream port and Stream key), then enter the same values in OBS. The key may contain letters, digits, `-` and `_`. The server address next to the port can be copied. Changes made while streaming apply from the next stream. A stream with the wrong key is rejected.

Use an H.264 encoder with a keyframe interval of 2 seconds. The archive has exactly the quality of the stream (Settings → Output → Streaming).

OBS streams to one address by default, so streaming here means not streaming to Twitch and so on. To do both, you need a multi-output plugin.

## Use

1. Run `obs-archive.exe`. The first time, enter your phone number with country code, the code Telegram sends you, and your two-step verification password if you have one, at the top of the window.
2. Click Start Streaming in OBS. There is no need to start recording.
3. Each file is uploaded as soon as it is finished, even while you are still live. The video and its contact sheet (about 2560 px wide, the limit for Telegram photos) are sent as one group.

Closing the window keeps the program running in the background, with a red dot icon in the system tray. Click the icon to open the window again. Right-click it for the log, the recordings folder, or to exit. Recording works before you log in to Telegram; the files are uploaded afterwards.

Do not exit or let the PC sleep before uploads finish. An interrupted upload starts again from the beginning the next time the program runs.

### Monitor window

| Section | Label | Meaning |
|---|---|---|
| Recording | Codec, Resolution | Format of the stream |
| | Frame rate, Bitrate | Measured values |
| | Current file | Size of the current file |
| | Split size | Size in MB at which a new file starts (editable) |
| | Stream port | Port for OBS (editable), with the server address to copy into OBS |
| | Stream key | Stream key (editable) |
| Upload | Upload to | Where files are uploaded: paste a channel or topic link, `@username`, or `me` for Saved Messages. Open opens it |
| | File, Progress | File being uploaded; amount sent, speed and time left |
| | Waiting | Files waiting |

The buttons at the bottom open the recordings folder, the log, the folder that contains `config.ini`, and this GitHub page.

## Multiple monitors: follow the mouse (optional)

`mouse_follow.lua` is an OBS script that adds a source called “鼠标跟随显示器” (display that follows the mouse): it shows whichever monitor the mouse is on.

1. Install it once: OBS → Tools → Scripts → `+`, and choose `mouse_follow.lua`.
2. In any scene, click `+` under Sources and choose “鼠标跟随显示器”.

It switches after the mouse has stayed on a monitor for about 0.2 seconds. The source is as large as the canvas, and monitors with other resolutions are scaled to fit. Do not move or delete `mouse_follow.lua` afterwards.

## Please note

- **Deletion is permanent**; files do not go to the Recycle Bin. Every `.mp4` in `recordings` is uploaded and deleted, so do not put other videos there.
- The check compares file sizes only. Files whose size does not match are kept for you to check. Failed uploads are kept and retried.
- Uploading while live uses upload bandwidth. If the bitrate is higher than your upload speed, files pile up, so watch your disk space. 15 Mbps is about 7 GB per hour.
- Only your own PC can reach the stream address.
- `config.ini` and the `telegram` folder give access to your account. **Do not share them.**

## Troubleshooting

| Problem | What to do |
|---|---|
| OBS cannot connect to the server | Start `obs-archive.exe` first and make sure it shows “Waiting for OBS”, and check that the port and stream key in OBS match the window |
| The log shows `Chat not found` | Check `chat`, and that your account is a member of the channel or group |
| Finished files are not uploaded | Look for errors in the log, and check whether a player has the file in `recordings` open |
| The log says a file was skipped because it is too large | It is over the limit for your account. Split it yourself |

## Files

| File | Purpose |
|---|---|
| `obs-archive.exe` | The program |
| `mouse_follow.lua` | OBS script: source that follows the mouse |
| `config.ini` | Settings |
| `recordings\` | Recordings waiting for upload |
| `uploaded.txt` | List of uploaded files (created automatically) |
| `log.txt` | Log (created automatically) |
| `telegram\` | Telegram login (created automatically) |

## Build it yourself

You need Visual Studio 2022 with “Desktop development with C++”, git, and about 15 GB of space.

Download and build the dependencies. This is needed once and takes 20 minutes or more:

```powershell
powershell -ExecutionPolicy Bypass -File setup-deps.ps1
```

Then build the program:

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```

The result is `deps\build\Release\obs-archive.exe`. The `deps` folder is not needed to run it.

## License

The code of this project is under the [MIT License](LICENSE). The compiled program statically links FFmpeg (LGPL 2.1), TDLib (BSL 1.0), OpenSSL (Apache 2.0), zlib and Dear ImGui (MIT); their licenses are in the `licenses` folder. You can use the scripts above to rebuild the program with your own modified FFmpeg.

This project is not affiliated with OBS or Telegram.
