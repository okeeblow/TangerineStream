# Tangerine Stream

- Main repo: [cooltrainer.dev/okeeblow/TangerineStream](https://cooltrainer.dev/okeeblow/TangerineStream)
- Mirror repo: [github.com/okeeblow/TangerineStream](https://github.com/okeeblow/TangerineStream)

[![Tangerine Stream’s animated About box in Winamp Classic Modern](screenshots/about.gif)](screenshots/about.mp4)

Play music from [Navidrome](https://www.navidrome.org/) and other [OpenSubsonic](https://opensubsonic.github.io/docs/) servers in the Media Library of 32-bit [WACUP](https://getwacup.com/), [Winamp 5.x](https://winamp.com/player/legacy), [Winamp3](https://ryanparman.com/posts/2003/winamp-5-wasabi-and-the-future/), and [Winamp 2.9](https://www.reddit.com/r/winamp/comments/1qbfox1/winamp_295_modernized_build_win11friendly/). Browse by cover art, drag albums onto the Playlist Editor, and follow along in WACUP’s Album Art and Lyrics windows.

![Tangerine Stream shows favorite albums below the player, lyrics, and album art in WACUP’s olive Classic Modern skin.](screenshots/classic-modern-olive-playback.png)

## Install

With WACUP closed, copy both `ml_tangerinestream.dll` and `in_tangerinestream.dll` into its `Plugins` folder. The first adds the library browser. The second handles playback.

To build from source, install the tools in the MSYS2 **MINGW32** shell.

```sh
pacman -S --needed mingw-w64-i686-gcc mingw-w64-i686-cmake mingw-w64-i686-ninja
```

Double-click [build-and-install.bat](build-and-install.bat) to build and copy both DLLs. For portable WACUP, set `WACUP_PLUGINS_DIR` to its `Plugins` folder first. To build with Visual Studio, install the **MSVC v143 14.44 x64/x86 build tools** and run `build-and-install.bat vs` from Command Prompt.

For an experimental 64-bit build, install the tools with `pacman -S --needed mingw-w64-ucrt-x86_64-{gcc,cmake,ninja}` in the MSYS2 **UCRT64** shell, then run `build.bat x64` from Command Prompt. With Visual Studio, use `build.bat vs x64`. Listening [requires 32-bit WACUP](https://getwacup.com/preview_x64/#:~:text=no%203rd%20party%20plug%2Din%20support) because the x64 preview lacks third-party plug-in support. [WACUP x64 preview notes](https://getwacup.com/preview_x64/)
