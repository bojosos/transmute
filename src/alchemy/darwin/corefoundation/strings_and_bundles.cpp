#include "alchemy/darwin/headless_additions.hpp"
#include "alchemy/darwin/corefoundation/cf_allocators.hpp"
#include "alchemy/darwin/headless_provider.hpp"

#include "alchemy/darwin/corefoundation/cf_encodings.hpp"
#include "alchemy/darwin/foundation/url_encoding.hpp"
#include "alchemy/host/locale.hpp"

#include <array>
#include <map>
#include <mutex>
#include <string>
#include <vector>

// CoreFoundation (headless-correct): the system encoding and the encodings
// the provider converts, CFStringCreateMutableCopy, CFStringNormalize over the
// host normalizer, and the toll-free bridged calls answered by the Foundation
// provider's classes: kCFAllocatorNull, CFAutorelease, the NoCopy strings,
// encoding names, CFBundle over NSBundle, CFURL over NSURL, and
// CFUserNotificationDisplayAlert (no user session: the text goes to stderr).
// Moved from darwin/identities/installer_frameworks.cpp (an installer
// binds them first); registered in both builds by install_darwin_frameworks.
namespace alchemy::darwin_headless {

void install_corefoundation_strings(ProcessContext& context, ObjcRuntime& objc, CoreFoundation& cf);   // cf_strings.cpp

namespace {

// CFString.h
constexpr std::uint32_t encoding_mac_roman = 0, encoding_latin1 = 0x201, encoding_ascii = 0x600,
    encoding_utf8 = 0x08000100, encoding_utf16 = 0x100, encoding_utf16be = 0x10000100,
    encoding_utf16le = 0x14000100, encoding_utf32 = 0x0c000100, encoding_utf32be = 0x18000100,
    encoding_utf32le = 0x1c000100;


class StringsAndBundles final : public Provider {
public:
    using Provider::Provider;
    std::mutex names_mutex;
    std::map<std::uint32_t, Address> encoding_names;
    void default_allocator(Address allocator) {
        if (!cf_allocators::accepted(context.objects(), allocator)) throw std::runtime_error("Alchemy CoreFoundation: allocators other than the default and CFAllocatorCreate's are unsupported");
    }
    Address create_url(Address text, Address base) {
        if (!text) return 0;
        const auto cls = class_named("NSURL");
        if (!base) return retained(send(cls, "URLWithString:", {text}));
        // The URL provider resolves references, including dot segments, against the base.
        if (!objc.lookup_imp(cls, objc.selector("URLWithString:relativeToURL:"))) return 0;
        return retained(send(cls, "URLWithString:relativeToURL:", {text, base}));
    }
    void install() {
        // A US-English macOS reports Mac Roman as the legacy system encoding.
        function(core_foundation_library, "_CFStringGetSystemEncoding", [](CpuState& s, GuestMemory&) {
            s.x[0] = encoding_mac_roman;
        });
        // The encodings the CoreFoundation provider converts: the built-in ones, and
        // those with a converter in the host's ICU (cf_encodings.cpp).
        function(core_foundation_library, "_CFStringIsEncodingAvailable", [](CpuState& s, GuestMemory&) {
            const auto encoding = static_cast<std::uint32_t>(s.x[0]);
            s.x[0] = encoding == encoding_ascii || encoding == encoding_utf8 || encoding == encoding_latin1 ||
                encoding == encoding_utf16 || encoding == encoding_utf16be || encoding == encoding_utf16le ||
                encoding == encoding_utf32 || encoding == encoding_utf32be || encoding == encoding_utf32le ||
                cf_encodings::converts(encoding);
        });
        function(core_foundation_library, "_CFStringCreateMutableCopy", [this](CpuState& s, GuestMemory&) {
            if (!s.x[2]) throw std::runtime_error("Alchemy CoreFoundation: CFStringCreateMutableCopy of NULL");
            if (s.x[1] && cf.length(s.x[2]) > s.x[1])
                throw std::runtime_error("Alchemy CoreFoundation: CFStringCreateMutableCopy beyond maxLength");
            s.x[0] = cf.mutable_copy(s.x[2]);
        });
        // CFStringNormalize over the host Unicode normalizer (host::locale::normalize).
        function(core_foundation_library, "_CFStringNormalize", [this](CpuState& s, GuestMemory&) {
            // CFStringNormalizationForm: D=0, KD=1, C=2, KC=3.
            if (s.x[1] > 3) throw std::runtime_error("Alchemy CoreFoundation: invalid CFStringNormalizationForm");
            auto units = cf.units(s.x[0]);
            if (units.empty()) return;
            using host::locale::Form;
            constexpr Form forms[] = {Form::d, Form::kd, Form::c, Form::kc};
            const std::u16string input(units.begin(), units.end());
            const auto output = host::locale::normalize(input, forms[s.x[1]]);
            if (!output) throw std::runtime_error("Alchemy CoreFoundation: CFStringNormalize failed (invalid UTF-16)");
            cf.replace_string_units(s.x[0], std::vector<std::uint16_t>(output->begin(), output->end()));
        });

        const auto null_allocator = context.allocate_guest(16);
        memory().fill_bytes(null_allocator, 0, 16);
        const auto null_slot = context.allocate_guest(8);
        memory().write64(null_slot, null_allocator);
        context.install_export(std::string(core_foundation_library), "_kCFAllocatorNull", {null_slot, ExportKind::data});
        function(core_foundation_library, "_CFAutorelease", [this](CpuState& s, GuestMemory&) {
            if (!s.x[0]) throw std::runtime_error("Alchemy CoreFoundation: CFAutorelease of NULL");
            s.x[0] = guest_call(objc_library, "_objc_autorelease", {s.x[0]});
        });
        // NoCopy: the characters are copied, then the buffer goes to its
        // deallocator at once (kCFAllocatorNull: the caller keeps it; a
        // CFAllocatorCreate allocator: CFAllocatorDeallocate).
        function(core_foundation_library, "_CFStringCreateWithCStringNoCopy", [this, null_allocator](CpuState& s, GuestMemory&) {
            default_allocator(s.x[0]);
            const auto deallocator = s.x[3];
            const auto result = cf.invoke("CFStringCreateWithCString", std::array<Address, 3>{0, s.x[1], s.x[2]});
            if (deallocator != null_allocator) {
                default_allocator(deallocator);
                if (deallocator) static_cast<void>(guest_call(core_foundation_library, "_CFAllocatorDeallocate", {deallocator, s.x[1]}));
                else static_cast<void>(guest_call(libsystem, "_free", {s.x[1]}));
            }
            s.x[0] = result;
        });
        // CFStringGetNameOfEncoding: CF's display names (a cached string, Get rule).
        function(core_foundation_library, "_CFStringGetNameOfEncoding", [this](CpuState& s, GuestMemory&) {
            const auto encoding = static_cast<std::uint32_t>(s.x[0]);
            std::lock_guard lock(names_mutex);
            if (const auto found = encoding_names.find(encoding); found != encoding_names.end()) { s.x[0] = found->second; return; }
            const auto name = cf_encodings::display_name(encoding);
            s.x[0] = name ? constant_string(*name) : 0;
            encoding_names.emplace(encoding, s.x[0]);
        });
        // CFBundle is toll-free bridged with the Foundation provider's NSBundle.
        function(core_foundation_library, "_CFBundleGetMainBundle", [this](CpuState& s, GuestMemory&) {
            s.x[0] = send(class_named("NSBundle"), "mainBundle");
        });
        function(core_foundation_library, "_CFBundleCreate", [this](CpuState& s, GuestMemory&) {
            default_allocator(s.x[0]);
            if (!s.x[1]) { s.x[0] = 0; return; }
            const auto path = cf.string(cf.url_path(s.x[1]));
            const auto bundle = send(class_named("NSBundle"), "bundleWithPath:", {path});
            context.objects().release(path);
            s.x[0] = retained(bundle);
        });
        function(core_foundation_library, "_CFBundleCopyBundleURL", [this](CpuState& s, GuestMemory&) {
            s.x[0] = s.x[0] ? retained(send(s.x[0], "bundleURL")) : 0;
        });
        function(core_foundation_library, "_CFBundleCopyResourceURL", [this](CpuState& s, GuestMemory&) {
            const auto path = s.x[0] ? send(s.x[0], "pathForResource:ofType:inDirectory:", {s.x[1], s.x[2], s.x[3]}) : 0;
            s.x[0] = path ? cf.file_url(cf.utf8(path), false) : 0;
        });
        function(core_foundation_library, "_CFBundleGetValueForInfoDictionaryKey", [this](CpuState& s, GuestMemory&) {
            s.x[0] = s.x[0] && s.x[1] ? send(s.x[0], "objectForInfoDictionaryKey:", {s.x[1]}) : 0;
        });
        // CFURL shares NSURL's scheme handlers.
        function(core_foundation_library, "_CFURLCreateWithString", [this](CpuState& s, GuestMemory&) {
            default_allocator(s.x[0]);
            // Only the string constructor requires a legal, escaped reference.
            // The byte constructor below lets NSURL escape invalid characters.
            if (cf.kind(s.x[1]) != ObjectKind::string || !url_encoding::valid_spelling(cf.utf8(s.x[1]))) {
                s.x[0] = 0;
                return;
            }
            s.x[0] = create_url(s.x[1], s.x[2]);
        });
        function(core_foundation_library, "_CFURLCreateWithBytes", [this](CpuState& s, GuestMemory&) {
            default_allocator(s.x[0]);
            const auto text = cf.invoke("CFStringCreateWithBytes", std::array<Address, 5>{0, s.x[1], s.x[2], s.x[3], 0});
            if (!text) { s.x[0] = 0; return; }
            s.x[0] = create_url(text, s.x[4]);
            context.objects().release(text);
        });
        function(core_foundation_library, "_CFURLCreateData", [this](CpuState& s, GuestMemory& m) {
            default_allocator(s.x[0]);
            // Go through the registered export so network URL extensions also participate.
            const auto text = guest_call(core_foundation_library, "_CFURLGetString", {s.x[1]});
            const auto length = cf.length(text);
            const auto size = cf.invoke("CFStringGetMaximumSizeForEncoding", std::array<Address, 2>{length, s.x[2]});
            const auto buffer = context.allocate_guest(std::max<Address>(size, 1));
            const auto used = context.allocate_guest(8);
            m.write64(used, 0);
            static_cast<void>(cf.invoke("CFStringGetBytes", std::array<Address, 9>{text, 0, length, s.x[2], '?', 0, buffer, size, used}));
            s.x[0] = cf.invoke("CFDataCreate", std::array<Address, 3>{0, buffer, m.read64(used)});
            context.release_guest(used);
            context.release_guest(buffer);
        });
        function(core_foundation_library, "_CFURLCreateCopyDeletingLastPathComponent", [this](CpuState& s, GuestMemory&) {
            default_allocator(s.x[0]);
            s.x[0] = s.x[1] ? retained(send(s.x[1], "URLByDeletingLastPathComponent")) : 0;
        });
        // CFAttributedStringCreate: CoreText's headless shell (darwin/shells.hpp).
        // No user session can show an alert: the text goes to stderr and the
        // call reports failure with the cancel response.
        function(core_foundation_library, "_CFUserNotificationDisplayAlert", [this](CpuState& s, GuestMemory& m) {
            std::string text = "Alchemy: CFUserNotificationDisplayAlert (no user session):";
            for (const auto object : {s.x[4], s.x[5]})
                if (object && cf.kind(object) == ObjectKind::string) text += " " + cf.utf8(object);
            text += "\n";
            static_cast<void>(context.output(2, std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())));
            const auto flags = m.read64(s.sp + 8); // after otherButtonTitle; timeout is in d0
            if (flags) m.write64(flags, 3); // kCFUserNotificationCancelResponse
            s.x[0] = static_cast<std::uint32_t>(-1);
        });
    }
};

} // namespace

void install_corefoundation_strings_and_bundles(ProcessContext& context, ObjcRuntime& objc, CoreFoundation& cf) {
    std::make_shared<StringsAndBundles>(context, objc, cf)->install();
    install_corefoundation_strings(context, objc, cf);
}

} // namespace alchemy::darwin_headless
