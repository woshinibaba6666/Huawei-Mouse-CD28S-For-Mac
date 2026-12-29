fn main() {
    cc::Build::new()
        .file("src/hid_bridge.c")
        .flag("-std=c11")
        .flag("-Wall")
        .flag("-Wextra")
        .compile("hid_bridge");
    // The screen-wake guard (--seize-daemon mode) is compiled into the same executable,
    // so its TCC identity matches the app and no separate helper authorization is needed.
    cc::Build::new()
        .file("src/seize_daemon.c")
        .flag("-std=c11")
        .flag("-Wall")
        .flag("-Wextra")
        .compile("seize_daemon");
    // CoreFoundation helper that selects the UI language from the system preferred
    // languages (and per-app language overrides).
    cc::Build::new()
        .file("src/locale.c")
        .flag("-std=c11")
        .flag("-Wall")
        .flag("-Wextra")
        .compile("locale");
    println!("cargo:rerun-if-changed=src/hid_bridge.c");
    println!("cargo:rerun-if-changed=src/seize_daemon.c");
    println!("cargo:rerun-if-changed=src/locale.c");
    println!("cargo:rustc-link-lib=framework=IOKit");
    println!("cargo:rustc-link-lib=framework=CoreFoundation");
}
