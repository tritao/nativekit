# NativeKit credentials module

`NativeKit::credentials` stores small opaque binary credentials in the current
OS user's protected credential store. It is optional and disabled by default;
enable it with `-DNK_BUILD_CREDENTIALS=ON`.

The portable C API is in `include/nativekit_credentials.h`. Values are limited
to 2048 bytes so callers can rely on the same contract across supported
backends. The service and account strings are lookup labels, not secret data.
The module does not enumerate credentials, write files as a fallback, or expose
application pairing policy. Calls are synchronous and may block, so use them
from a worker thread rather than a UI thread.

Current backends are Windows Credential Manager, macOS/iOS Keychain, and the
freedesktop Secret Service on Linux. The Linux backend opens libsecret
(`libsecret-1.so.0`, 0.19 or later) on first use, so building needs no
development package; GNOME Keyring and compatible Secret Service providers
serve requests at runtime. Without libsecret, and on other targets, calls
return `NK_ERROR_UNSUPPORTED`. Browser storage needs a separate WebCrypto-backed
implementation and is not represented as an OS keyring.

If the operating-system store cannot be reached or denies access, the API
returns an error. It never falls back to plaintext storage.

`nk_credentials_get_without_ui` reads like `nk_credentials_get` but never lets
the OS show a prompt: on macOS an item the keychain would ask for (its access
list does not name the calling program, or the keychain is locked) returns
`NK_ERROR_PERMISSION_DENIED`. It is meant for a background process that must
not wait on a dialog, such as one moving its secrets elsewhere. Windows never
asks; on Linux, where the Secret Service cannot be told not to, it returns
`NK_ERROR_UNSUPPORTED`.

Build and run the module contract test with the usual NativeKit CMake options
plus `-DNK_BUILD_CREDENTIALS=ON`. The test uses a unique temporary service key
and deletes it after the round trip.
