#include "alchemy/darwin/kit/completion/completion_kit.hpp"

#include <vector>

// Add NSCopying to NSURL, NSDate, NSLocale and NSNumber where the provider
// lacks -copyWithZone:. Copying an immutable value retains the same object.
// NSTimeZone implements it in value_classes.cpp. Probing +localTimeZone
// here would put a provider temporary on the guest's autorelease queue.
namespace alchemy::gui::completion_kit {

void install_immutable_copies(Support& support) {
    auto* sp = &support;
    std::vector<Address> samples;
    samples.push_back(support.cf.file_url("/", true));
    samples.push_back(support.cf.date(0));
    samples.push_back(support.cf.integer(0));
    if (const auto locale_class = support.objc.find_class("NSLocale")) samples.push_back(support.send_id(support.send_id(locale_class, "systemLocale"), "retain"));
    const auto copy_selector = support.objc.selector("copyWithZone:");
    for (const auto sample : samples) {
        if (!sample) continue;
        const auto cls = support.objc.object_class(sample);
        if (!support.objc.responds(sample, copy_selector)) {
            support.method(cls, "copyWithZone:", [sp](CpuState& s, GuestMemory&) { s.x[0] = sp->send_id(s.x[0], "retain"); }, "@@:^v");
            if (!support.objc.responds(sample, support.objc.selector("copy")))
                support.method(cls, "copy", [sp](CpuState& s, GuestMemory&) { s.x[0] = sp->send_id(s.x[0], "retain"); }, "@@:");
        }
        sp->send_id(sample, "release");
    }
}

} // namespace alchemy::gui::completion_kit
