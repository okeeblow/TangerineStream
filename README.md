# Tangerine Stream

Play music from Navidrome and other OpenSubsonic servers in the Media Library of 32-bit WACUP. Browse by cover art, drag albums onto the Playlist Editor, and follow along in WACUP’s Album Art and Lyrics windows.

![Tangerine Stream shows favorite albums below the player, lyrics, and album art in WACUP’s olive Classic Modern skin.](screenshots/classic-modern-olive-playback.png)

## Install

With WACUP closed, copy both `ml_tangerinestream.dll` and `in_tangerinestream.dll` into its `Plugins` folder. The first adds the library browser. The second handles playback.

To build from source, install the tools in the MSYS2 **MINGW32** shell.

```sh
pacman -S --needed mingw-w64-i686-gcc mingw-w64-i686-cmake mingw-w64-i686-ninja
```

Double-click [build-and-install.bat](build-and-install.bat) to build and copy both DLLs. For portable WACUP, set `WACUP_PLUGINS_DIR` to its `Plugins` folder first. To build with Visual Studio, install the **MSVC v143 14.44 x64/x86 build tools** and run `build-and-install.bat vs` from Command Prompt.

For an experimental 64-bit build, install the tools with `pacman -S --needed mingw-w64-ucrt-x86_64-{gcc,cmake,ninja}` in the MSYS2 **UCRT64** shell, then run `build.bat x64` from Command Prompt. With Visual Studio, use `build.bat vs x64`. Listening [requires 32-bit WACUP](https://getwacup.com/preview_x64/#:~:text=no%203rd%20party%20plug%2Din%20support) because the x64 preview lacks third-party plug-in support. [WACUP x64 preview notes](https://getwacup.com/preview_x64/)

## Connect a server

Open **Tangerine Stream** in the Media Library and click **Add server**. Enter your server’s base URL, including any subpath, and your username and password. Leave **Display name** blank to use `username @ server URL`. Tangerine Stream detects Navidrome automatically and uses its API to browse the library and receive change notifications. Other servers use the OpenSubsonic API.

To add another server or change streaming quality, open **Preferences → Plug-ins → Media Library**, select **Tangerine Stream**, and click **Configure**. Each server appears by name in the Media Library. Check **Show shared root** to group them under **Tangerine Stream**. Each server has its own quality settings. Metered connections default to MP3 at up to 192 kbps. Unmetered connections let the server choose.

Open **Library → Export → Tangerine Stream connections and settings** to back up your connections, streaming and cache preferences, and library views. You can also choose **Export** in server settings. Choose JSON for a readable file, or choose a protected backup and set a passphrase to include passwords. Open **Import** on Welcome or in server settings, review the accounts, and click **Save**. For a new account imported from JSON, enter its password before saving.

## Change the library view

Click a server in the tree to browse its library. Ctrl-click another server to include it. The button beside Search shows **\<Selected\>** when you select a subset. Choose **\<All\>** there to select every server.

Open **≡** at the right of the search bar, or press **F2** to edit the current view. Choose a simple list, album covers, or up to three filters such as Genre, Artist and Album. The menu also lets you choose columns, set the cover size and show the selected album’s tracks below or beside its art. Tangerine Stream remembers the layout for each category.

## Listen offline

Select tracks and choose **Cache → Keep offline**, or enable **Automatically keep server favorites offline** in Configure. Pinned tracks and downloaded favorites use space outside the shared rolling cache, which defaults to 1 GiB.

Choose **≡ → Work offline** to browse what you’ve already visited. Downloaded tracks play offline. Tangerine Stream saves your listens across restarts and submits them when your server is reachable.
