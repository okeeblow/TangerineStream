# Winamp and Wasabi SDKs

Tangerine Stream builds against WACUP’s Winamp 5.666 headers by default. To use another Winamp SDK, set `WACUP_SDK_HOME` to its directory. The Media Library plug-in uses the legacy Media Library ABI. The build also uses the Wasabi and Agave service headers from `Winamp-5.55` because they’re missing from the 5.666 collection.

| Directory | Contents |
| --- | --- |
| `Winamp-2.90` | Media Library headers and an example plug-in from Nullsoft’s Winamp 2.90 SDK forum release. |
| `Winamp3-build488` | All 597 files from the required Wasabi SDK component in Nullsoft’s Winamp3 build 488 installer. |
| `Wasabi-SDK-499g8` | Complete Wasabi Development SDK for component ABI 7, including the optional example components and the source for the Media Library and Playlist Editor. |
| `Wasabi-ABI8-49d2930` | Wasabi framework and examples at commit `49d293042ce17b0d137b2e4c6fc82a52bdb05091`. See `src/wac/wac.h` for the component ABI 8 declaration. |
| `Winamp-5.55` | Nullsoft’s Winamp 5.55 SDK, unpacked. |
| `Winamp-5.666` | WACUP’s collection of Winamp 5.666 headers. |
| `Winamp-5.9` | SDK files from Winamp SA’s 5.9.0.0 installer. |
| `WACUP` | A Windows shortcut to WACUP’s announcement about plans for a dedicated SDK. |

The Winamp SDK files still have their original notices and line endings. The build 488 SDK includes a copy of the Mozilla Public License 1.1 with the Expat source. The 499g8 installer writes `docs/codingstyle.txt` twice; the first copy is in `installer-alternates/docs/codingstyle.txt`.

## Winamp 2.90 Media Library

`Winamp-2.90/gen_ml/ml_ipc_0313.h` is a Tangerine Stream addition to the original SDK. It implements part of the later C++ navigation API with the tree messages in 2.90’s `ml.h`. A plug-in can append rows, look up their IDs, read or change the selection, and delete its branches. Use the helpers on the Media Library UI thread for as long as those rows exist.

The 2.90 tree displays titles in the Windows ANSI code page and can’t store invariant names. To skin a list, use `ML_IPC_SKIN_LISTVIEW`; to remove the skin, use `ML_IPC_UNSKIN_LISTVIEW`.

## Original download checksums

| File | SHA-256 |
| --- | --- |
| `winamp290-mlsdk.zip` | `2f8cc4fc43071b06ee3533d014336bf748ccd48ad1ac7c701a2469fbb832f058` |
| `wasabi-sdk_build488.exe` | `4117051c3271cbe3600aeeb239e94b7a772e99a1c61ddcd352cec9ca616893e2` |
| `wasabi-sdk499g8.exe` | `26028ea533c6b2dfd80587d80b1b3a629f2aec91da1b8caf3bf130b39e1c90f8` |
| `WA5.9_SDK.exe` | `1f14e0c73251ea899ac10754e40e219ebbe0a2f5827f8de1b88cc698749598c5` |
