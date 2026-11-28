# Building the fox-hsinstall prebuilt

Static musl aarch64 binary, NDK clang as the linker driver
(the default `cc` is x86_64 and cannot link aarch64 objects;
plain `CC_<target>` exports are ignored — pass `-C linker`
via RUSTFLAGS explicitly):

  export RUSTFLAGS="-C linker=/opt/android-sdk/ndk/29.0.14206865/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android21-clang"
  cargo build --release --target aarch64-unknown-linux-musl --offline

Output: target/aarch64-unknown-linux-musl/release/fox-hsinstall
(stripped by the release profile). Copy to
recovery/root/system/bin/fox-hsinstall and commit the prebuilt;
`adb push` it to /system/bin/fox-hsinstall on a live recovery to
test without a full rebuild.
