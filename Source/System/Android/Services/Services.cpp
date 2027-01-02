#include "System/Memory/Memory.hpp"
#include "System/Android/Binder/Parcel.hpp"
#include "System/Android/Binder/BinderNode.hpp"
#include "System/Core/DebugFlags.hpp"
#include <cstdio>
#include <cstring>
#include <algorithm>

namespace arm64emu::yggdrasil {
namespace {
constexpr uint32_t STATUS_CODE = 0x08;
constexpr uint32_t SYSTEM_HEADER = 0x53595354; // B_PACK_CHARS('S','Y','S','T')
constexpr const char *DESCRIPTOR = "android.os.IServiceManager";
// IServiceManager transaction codes of the pinned image's libbinder (LineageOS 22.2, frameworks/native
// libs/binder/aidl/android/os/IServiceManager.aidl): getService2 sits at 2, and checkService and getService2
// return the Service union, and updatableViaApex answers null (no APEX-updatable HAL here). The other methods
// answer UNKNOWN_TRANSACTION.
enum : uint32_t {
    GET_SERVICE = 1, GET_SERVICE_2 = 2, CHECK_SERVICE = 3, ADD_SERVICE = 4, LIST_SERVICES = 5,
    IS_DECLARED = 8, GET_DECLARED_INSTANCES = 9, UPDATABLE_VIA_APEX = 10,
};
// Virtual device manifest. Declarations describe implemented HAL instances,
// independently of app lifetimes. The allocator is owned by the Binder realm.
constexpr const char *ALLOCATOR = "android.hardware.graphics.allocator.IAllocator/default";
// The passthrough mapper HAL beside it, as a device's VINTF manifest declares it: on API 35, libui's Gralloc5
// loads mapper.<suffix>.so only through openDeclaredPassthroughHal("mapper", suffix), which asks isDeclared
// ("mapper/" + suffix). The suffix is GraphicsAllocator's getIMapperLibrarySuffix.
constexpr const char *MAPPER = "mapper/bifrost";
bool service_name(const std::string &name) {
    return !name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-' || c == '.' || c == '/';
    });
}
} // namespace
int BinderNode::service_transaction(const bf_binder_transaction &tx, Memory &mem, int tid, FdTable& fds) {
    if (!domain_->services.count(ALLOCATOR)) {
        auto object = std::make_shared<Object>();
        object->host_service = Object::HostService::GraphicsAllocator;
        object->strong = 1;
        domain_->services.emplace(ALLOCATOR, BinderService{object, 8, 63});
    }
    domain_->declared_services.insert(ALLOCATOR);
    domain_->declared_services.insert(MAPPER);
    for (const auto& [name, service] : {std::pair{"processinfo", Object::HostService::ProcessInfo},
                                        std::pair{"permission", Object::HostService::Permission}}) {
        if (domain_->services.count(name)) continue;
        auto object = std::make_shared<Object>();
        object->host_service = service;
        object->strong = 1;
        domain_->services.emplace(name, BinderService{object, 8, 12});
    }
    // Reserve the local response before changing registry/object ownership.
    uint64_t reservation = 64;
    if (tx.code == GET_DECLARED_INSTANCES) {
        reservation = 128;
    } else if (tx.code == LIST_SERVICES) {
        reservation = 8;
        for (const auto &entry : domain_->services)
            reservation += 4 + ((2 * (entry.first.size() + 1) + 3) & ~uint64_t(3));
    }
    uint64_t free_bytes = 0;
    for (const auto &range : free_)
        free_bytes += range.second;
    if (sys_dbg().binder_trace)
        fprintf(stderr, "[binder] registry tid=%d code=%#x flags=%#x data=%llu offsets=%llu mapped=%d memory=%d free=%llu queued=%llu\n",
                tid, tx.code, tx.flags, (unsigned long long)tx.data_size,
                (unsigned long long)tx.offsets_size, !!mapping_, memory_ == &mem,
                (unsigned long long)free_bytes, (unsigned long long)queued_bytes_);
    if (!mapping_ || memory_ != &mem || tx.flags & BF_TF_ONE_WAY ||
        replies_[tid].size() + 2 > 256 || queued_bytes_ > free_bytes ||
        reservation > free_bytes - queued_bytes_) {
        fail(tid, BF_BR_FAILED_REPLY, ENOMEM);
        return 0;
    }
    Event reply(BF_BR_REPLY);
    reply.transaction.code = tx.code;
    AndroidParcelWriter result;
    try {
        std::vector<uint8_t> data(tx.data_size);
        if (!data.empty())
            mem.read(tx.buffer, data.data(), data.size());
        AndroidParcelReader input(data);
        if (tx.code == 0x5f504e47) { // PING_TRANSACTION: no interface token
            input.finish();
            if (tx.offsets_size)
                throw std::invalid_argument("unexpected Binder objects");
            result.write<int32_t>(0);
            reply.transaction.flags = STATUS_CODE;
        } else if (tx.code == 0x5f4e5446) { // INTERFACE_TRANSACTION
            input.finish();
            if (tx.offsets_size)
                throw std::invalid_argument("unexpected Binder objects");
            result.ascii_string(DESCRIPTOR);
        } else {
            input.read<int32_t>(); // StrictMode policy
            input.read<int32_t>(); // WorkSource UID
            if (input.read<uint32_t>() != SYSTEM_HEADER || input.ascii_string(64) != DESCRIPTOR)
                throw std::invalid_argument("wrong service-manager interface");
            if ((tx.code < GET_SERVICE || tx.code > LIST_SERVICES) && tx.code != IS_DECLARED &&
                    tx.code != GET_DECLARED_INSTANCES && tx.code != UPDATABLE_VIA_APEX) {
                result.write<int32_t>(-EBADMSG); // Android UNKNOWN_TRANSACTION
                reply.transaction.flags = STATUS_CODE;
            } else if (tx.code == LIST_SERVICES) { // listServices(dumpPriority)
                uint32_t priority = input.read<uint32_t>();
                input.finish();
                if (tx.offsets_size)
                    throw std::invalid_argument("unexpected Binder objects");
                result.write<int32_t>(0); // AIDL Status: no exception
                std::vector<std::string> names;
                for (const auto &entry : domain_->services)
                    if (entry.second.object->reachable() &&
                        (entry.second.dump_priority & priority))
                        names.push_back(entry.first);
                result.write<int32_t>(names.size());
                for (const auto &name : names)
                    result.ascii_string(name);
            } else {
                std::string name = input.ascii_string(127);
                if (!service_name(name))
                    throw std::invalid_argument("invalid service name");
                if (tx.code == UPDATABLE_VIA_APEX) { // updatableViaApex(name): @nullable String, null here
                    input.finish();
                    if (tx.offsets_size)
                        throw std::invalid_argument("unexpected Binder objects");
                    result.write<int32_t>(0);
                    result.write<int32_t>(-1);
                } else if (tx.code == IS_DECLARED || tx.code == GET_DECLARED_INSTANCES) {
                    input.finish();
                    if (tx.offsets_size)
                        throw std::invalid_argument("unexpected Binder objects");
                    result.write<int32_t>(0);
                    if (tx.code == IS_DECLARED) { // isDeclared(instance)
                        result.write<int32_t>(domain_->declared_services.count(name) != 0);
                    } else { // getDeclaredInstances(interface)
                        std::vector<std::string> instances;
                        const auto prefix = name + "/";
                        for (const auto& declaration : domain_->declared_services)
                            if (declaration.compare(0, prefix.size(), prefix) == 0)
                                instances.push_back(declaration.substr(prefix.size()));
                        result.write<int32_t>(instances.size());
                        for (const auto& instance : instances) result.ascii_string(instance);
                    }
                } else if (tx.code == ADD_SERVICE) { // addService(name, binder, allowIsolated, dumpPriority)
                    if (name == ALLOCATOR || name == "processinfo" || name == "permission")
                        throw std::invalid_argument("realm service cannot be replaced");
                    if ((name == "media.resource_manager" && sender_uid_ != 1013) ||
                        (name == "media.extractor" && sender_uid_ != 1040) ||
                        (name.rfind("android.hardware.media.c2.IComponentStore/", 0) == 0 && sender_uid_ != 1046))
                        throw std::invalid_argument("wrong media-service UID");
                    uint64_t offset = input.position();
                    auto flat = input.read<bf_flat_binder>();
                    // Parcel::finishFlattenBinder appends an int32 stability
                    // representation even for a null Binder. It is not part
                    // of flat_binder_object or the kernel's offsets array.
                    int32_t stability = input.read<int32_t>();
                    int32_t isolated = input.read<int32_t>();
                    uint32_t priority = input.read<uint32_t>();
                    input.finish();
                    if (tx.offsets_size != 8 || mem.load<uint64_t>(tx.offsets) != offset ||
                        (flat.type != BF_BINDER_TYPE_BINDER &&
                         flat.type != BF_BINDER_TYPE_HANDLE) ||
                        !flat.binder || (isolated != 0 && isolated != 1) || (priority & ~31u) ||
                        (stability != 0 && stability != 3 && stability != 12 && stability != 63))
                        throw std::invalid_argument("invalid service registration");
                    auto existing = domain_->services.find(name);
                    if (existing == domain_->services.end() && domain_->services.size() >= 256)
                        throw std::invalid_argument("service registry full");
                    std::shared_ptr<Node> replaced_owner;
                    if (existing != domain_->services.end()) {
                        // Keep promotion alive through replacement: teardown
                        // removes owned services and could invalidate existing.
                        replaced_owner = domain_->promote(existing->second.object->owner);
                        if (replaced_owner &&
                            static_cast<BinderNode *>(replaced_owner.get())->incoming_.size() + 2 > 256)
                            throw std::invalid_argument("service owner queue full");
                    }
                    Event incoming;
                    incoming.payload = std::move(data);
                    int error = translate_objects(*this, incoming, mem, tx, tid, fds);
                    if (error) {
                        result.write<int32_t>(error);
                        reply.transaction.flags = STATUS_CODE;
                    } else {
                        auto object = incoming.references.at(0).object;
                        change_reference(object, 1, 0); // Registry owns a strong reference.
                        if (existing != domain_->services.end()) {
                            // Another owner's registration is shadowed, not dropped; the
                            // owner replacing its own entry leaves nothing to restore.
                            if (replaced_owner && replaced_owner.get() != this) {
                                auto& stack = domain_->shadowed[name];
                                stack.push_back(existing->second);
                                if (stack.size() > BinderDomain::MAX_SHADOWED) {
                                    change_reference(stack.front().object, -1, 0);
                                    stack.erase(stack.begin());
                                }
                            } else change_reference(existing->second.object, -1, 0);
                        }
                        domain_->services[name] = {object, priority, stability};
                        for (const auto &ref : incoming.references) {
                            auto handle = handles_.find(ref.handle);
                            --handle->second.temporary_strong;
                            change_reference(ref.object, -1, 0);
                            prune_handle(handle);
                        }
                        result.write<int32_t>(0);
                    }
                } else { // getService, getService2, checkService: all nonblocking.
                    input.finish();
                    if (tx.offsets_size)
                        throw std::invalid_argument("unexpected Binder objects");
                    result.write<int32_t>(0);
                    // Service union, as libbinder's Service::writeToParcel writes it behind the
                    // reply's non-null marker: tag serviceWithMetadata, writeParcelable's non-null
                    // marker, then ServiceWithMetadata (size, binder, isLazyService).
                    const bool service_union = tx.code != GET_SERVICE;
                    uint64_t metadata_size = 0;
                    if (service_union) {
                        result.write<int32_t>(1);
                        result.write<int32_t>(0);
                        result.write<int32_t>(1);
                        metadata_size = result.bytes.size();
                        result.write<int32_t>(0);
                    }
                    auto found = domain_->services.find(name);
                    bf_flat_binder flat{BF_BINDER_TYPE_BINDER, 0, 0, 0};
                    int32_t stability = 0;
                    if (found != domain_->services.end() && found->second.object->reachable()) {
                        auto object = found->second.object;
                        stability = found->second.stability;
                        auto handle =
                            std::find_if(handles_.begin(), handles_.end(), [&](const auto &entry) {
                                return entry.second.object == object;
                            });
                        if (object->strong >= 1000000 ||
                            (handle == handles_.end() &&
                             (handles_.size() >= 1024 || !next_handle_)))
                            throw std::invalid_argument("service handle limit");
                        uint32_t id;
                        if (handle == handles_.end()) {
                            id = next_handle_++;
                            Handle value;
                            value.object = object;
                            handles_[id] = value;
                        } else
                            id = handle->first;
                        ++handles_.at(id).temporary_strong;
                        change_reference(object, 1, 0);
                        reply.references.push_back({id, false, object});
                        if (domain_->promote(object->owner).get() == this) {
                            flat.binder = object->pointer;
                            flat.cookie = object->cookie;
                        } else {
                            flat.type = BF_BINDER_TYPE_HANDLE;
                            flat.binder = id;
                        }
                    }
                    uint64_t offset = result.bytes.size();
                    result.write(flat);
                    result.write(stability);
                    if (service_union) {
                        result.write<int32_t>(0); // isLazyService
                        const int32_t size = static_cast<int32_t>(result.bytes.size() - metadata_size);
                        std::memcpy(result.bytes.data() + metadata_size, &size, sizeof(size));
                    }
                    reply.transaction.data_size = result.bytes.size();
                    if (flat.binder) {
                        reply.transaction.offsets_size = 8;
                        while (result.bytes.size() & 7)
                            result.write<uint8_t>(0);
                        result.write(offset);
                    }
                }
            }
        }
    } catch (const std::invalid_argument &error) {
        if (sys_dbg().binder_trace)
            fprintf(stderr, "[binder] registry tid=%d code=%#x rejected: %s\n",
                    tid, tx.code, error.what());
        result.bytes.clear();
        result.write<int32_t>(-EINVAL);
        reply.transaction.flags = STATUS_CODE;
    }
    if (!reply.transaction.data_size)
        reply.transaction.data_size = result.bytes.size();
    reply.payload = std::move(result.bytes);
    queued_bytes_ += std::max<uint64_t>(8, (reply.payload.size() + 7) & ~uint64_t(7));
    replies_[tid].push_back(Event{BF_BR_TRANSACTION_COMPLETE});
    replies_[tid].push_back(std::move(reply));
    ready_.notify_all();
    return 0;
}
} // namespace arm64emu::yggdrasil
