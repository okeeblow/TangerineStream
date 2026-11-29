# WACUP input adapter

32-bit WACUP uses the [Winamp input adapter](decoder_x86.cpp) and is
Tangerine Stream's default build target. The wacup_x64 adapter is for
the experimental 64-bit build. Both builds share the same Media Library plug-in
source.

In WACUP preview `1.99.57.25464`, the 32-bit player scans `Plugins` for
`in_*.dll` and `ml_*.dll` at startup and loads both Tangerine Stream DLLs.
The 64-bit `winamp.dll` starts plug-ins in those two categories from built-in
filename lists. The lists contain exactly the 38 input plug-ins and seven Media
Library plug-ins bundled with that preview. The loader skips
`in_tangerinestream.dll` and `ml_tangerinestream.dll` before it asks either for
its plug-in descriptor. [WACUP x64 preview notes](https://getwacup.com/preview_x64/)

The Input and Media Library pages in 64-bit WACUP's Preferences still scan for
those filename patterns. They open matching DLLs with `LOAD_LIBRARY_AS_DATAFILE`
to read resources without executing plug-in code. On a fresh install, adding
both Tangerine DLLs and one diagnostic DLL of each type brought the lists to
40 input and nine Media Library entries. All four appeared by filename. Neither
diagnostic DLL ran. [Windows loader documentation](https://learn.microsoft.com/en-us/windows/win32/api/libloaderapi/nf-libloaderapi-loadlibraryexw)
