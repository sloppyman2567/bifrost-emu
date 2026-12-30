// android_properties: which source wins when load_android_properties merges a root's property files.
#include "System/Android/Properties/Properties.hpp"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

namespace fs = std::filesystem;
using Properties = std::map<std::string, std::string>;
using arm64emu::yggdrasil::load_android_properties;

static const char* const kPartitions[] = {"odm", "product", "system_ext", "system", "vendor"};

static int failures = 0;
static void expect(const Properties& props, const std::string& name, const std::string& wanted, const char* what) {
    const auto found = props.find(name);
    const std::string got = found == props.end() ? "(missing)" : found->second;
    if (got == wanted) return;
    std::fprintf(stderr, "%s: %s is '%s', wanted '%s'\n", what, name.c_str(), got.c_str(), wanted.c_str());
    ++failures;
}
// The plain key and every partition's copy.
static void expect_field(const Properties& props, const std::string& field, const std::string& wanted, const char* what) {
    expect(props, "ro.product." + field, wanted, what);
    for (const char* partition : kPartitions)
        expect(props, std::string("ro.product.") + partition + "." + field, wanted, what);
}
static void write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

int main() {
    char pattern[] = "/tmp/bifrost-properties-XXXXXX";
    if (!mkdtemp(pattern)) return 1;
    const fs::path root = pattern;
    setenv("TZ", "Asia/Tokyo", 1);

    // An image names its own device on the partition copies only, as the LineageOS GSI does.
    write(root / "system/build.prop", "ro.product.system.model=mainline\nro.product.system.brand=Android\nro.debuggable=1\n"
                                      "ro.build.fingerprint=generic/image\nro.kernel.qemu=1\n");
    write(root / "product/etc/build.prop", "ro.product.product.model=LineageOS GSI on ARM64\n");
    const fs::path overrides = root / "debug_ramdisk/adb_debug.prop";

    // Without an override, and with a file that holds only other settings, the device is Bifrost's own.
    for (const char* text : {"", "media.c2.hal.selection=aidl\nro.soc.model=Fixture SoC\n"}) {
        if (*text) write(overrides, text);
        const Properties props = load_android_properties(root);
        expect_field(props, "brand", "Bifrost", "default identity");
        expect_field(props, "manufacturer", "Bifrost", "default identity");
        expect_field(props, "model", "Bifrost Emulator", "default identity");
        expect_field(props, "device", "bifrost", "default identity");
        expect_field(props, "name", "bifrost", "default identity");
        expect(props, "ro.build.fingerprint", "generic/image", "the image's fingerprint");
        expect(props, "ro.debuggable", "0", "debug flag over the image's");
        expect(props, "dalvik.vm.heapsize", "512m", "built-in default");
        expect(props, "persist.sys.timezone", "Asia/Tokyo", "host time zone");
        if (*text) expect(props, "ro.soc.model", "Fixture SoC", "override outside the identity");
    }

    // A plain field reaches every partition's copy; the other fields stay Bifrost's.
    write(overrides, "ro.product.model=Fixture Model\n");
    Properties props = load_android_properties(root);
    expect_field(props, "model", "Fixture Model", "model override");
    expect_field(props, "brand", "Bifrost", "field beside a model override");
    expect_field(props, "device", "bifrost", "field beside a model override");

    // A partition's copy that is overridden itself keeps its own value, whichever line comes first.
    for (const char* text : {"ro.product.model=Fixture Model\nro.product.vendor.model=Vendor Model\n",
                             "ro.product.vendor.model=Vendor Model\nro.product.model=Fixture Model\n"}) {
        write(overrides, text);
        props = load_android_properties(root);
        expect(props, "ro.product.vendor.model", "Vendor Model", "explicit partition copy");
        for (const char* name : {"ro.product.model", "ro.product.odm.model", "ro.product.product.model",
                                 "ro.product.system_ext.model", "ro.product.system.model"})
            expect(props, name, "Fixture Model", "copies beside an explicit one");
    }

    // A partition's copy alone changes only itself.
    write(overrides, "ro.product.vendor.model=Vendor Model\n");
    props = load_android_properties(root);
    expect(props, "ro.product.vendor.model", "Vendor Model", "partition copy alone");
    expect(props, "ro.product.model", "Bifrost Emulator", "plain field beside a partition copy");
    expect(props, "ro.product.system.model", "Bifrost Emulator", "other copy beside a partition copy");

    // Overrides also beat the image, the built-in defaults and the host's time zone. Only identity fields have
    // partition copies: ro.product.cpu.abilist gets none.
    write(overrides, "ro.kernel.qemu=0\ndalvik.vm.heapsize=1g\npersist.sys.timezone=Europe/Paris\n"
                     "ro.product.cpu.abilist=fixture-abi\nro.product.brand=\n");
    props = load_android_properties(root);
    expect(props, "ro.kernel.qemu", "0", "override of an image value");
    expect(props, "dalvik.vm.heapsize", "1g", "override of a built-in default");
    expect(props, "persist.sys.timezone", "Europe/Paris", "override of the host time zone");
    expect(props, "ro.product.cpu.abilist", "fixture-abi", "override of the ABI list");
    expect(props, "ro.product.vendor.cpu.abilist", "(missing)", "no copies outside the identity");
    expect_field(props, "brand", "", "empty override");

    fs::remove_all(root);
    if (failures) return 1;
    std::puts("android_properties: OK");
    return 0;
}
