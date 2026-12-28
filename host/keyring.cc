#include "keyring.h"

#include <libsecret/secret.h>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace stain::keyring {
namespace {
constexpr SecretSchema schema = [] {
    SecretSchema result{};
    result.name = "org.stain.PlayerSession";
    result.flags = SECRET_SCHEMA_NONE;
    result.attributes[0] = {"profile", SECRET_SCHEMA_ATTRIBUTE_STRING};
    return result;
}();
constexpr size_t limit = 128 * 1024;

// Use a fresh proxy to observe locking between operations. Avoid the
// convenience APIs that can ask to unlock or create a default collection.
template<class Action>
Result access(const std::string& profile, Action action) {
    if (profile.empty() || !g_utf8_validate(profile.data(), profile.size(), nullptr))
        return Result::unavailable;
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    std::jthread timer([cancel](std::stop_token stop) {
        std::mutex mutex;
        std::unique_lock lock(mutex);
        std::condition_variable_any wake;
        wake.wait_for(lock, stop, std::chrono::seconds(3), [] { return false; });
        if (!stop.stop_requested()) g_cancellable_cancel(cancel);
    });
    g_autoptr(SecretService) service = secret_service_open_sync(
        SECRET_TYPE_SERVICE, nullptr, SECRET_SERVICE_OPEN_SESSION, cancel, nullptr);
    if (!service) return Result::unavailable;
    g_autoptr(SecretCollection) collection = secret_collection_for_alias_sync(
        service, SECRET_COLLECTION_DEFAULT, SECRET_COLLECTION_NONE, cancel, nullptr);
    if (!collection || secret_collection_get_locked(collection)) return Result::unavailable;
    g_autoptr(GHashTable) attrs = secret_attributes_build(&schema, "profile", profile.c_str(), nullptr);
    return action(collection, attrs, cancel);
}

Result find(const std::string& profile, std::string* output) {
    return access(profile, [output](SecretCollection* collection, GHashTable* attrs, GCancellable* cancel) {
        g_autoptr(GError) error = nullptr;
        g_autolist(SecretItem) items = secret_collection_search_sync(
            collection, &schema, attrs, SECRET_SEARCH_ALL, cancel, &error);
        if (error) return Result::unavailable;
        if (!items) return Result::missing;
        if (!output) {
            for (auto entry = items; entry; entry = entry->next) {
                auto item = SECRET_ITEM(entry->data);
                if (secret_item_get_locked(item) || !secret_item_delete_sync(item, cancel, nullptr))
                    return Result::unavailable;
            }
            return Result::ok;
        }

        // Don't guess which sign-in is current if the provider has duplicates.
        auto item = SECRET_ITEM(items->data);
        if (items->next || secret_item_get_locked(item) || !secret_item_load_secret_sync(item, cancel, nullptr))
            return Result::unavailable;
        g_autoptr(SecretValue) secret = secret_item_get_secret(item);
        if (!secret) return Result::unavailable;
        gsize size;
        auto data = secret_value_get(secret, &size);
        if (!data || !size || size > limit || !g_utf8_validate(data, size, nullptr))
            return Result::unavailable;
        output->assign(data, size);
        return Result::ok;
    });
}
} // namespace

Result load(const std::string& profile, std::string& value) {
    value.clear();
    return find(profile, &value);
}

bool save(const std::string& profile, const std::string& value) {
    if (value.empty() || value.size() > limit || !g_utf8_validate(value.data(), value.size(), nullptr))
        return false;
    return access(profile, [&](SecretCollection* collection, GHashTable* attrs, GCancellable* cancel) {
        g_autoptr(SecretValue) secret = secret_value_new(value.data(), value.size(), "application/json");
        g_autoptr(SecretItem) item = secret_item_create_sync(collection, &schema, attrs, "Stain sign-in",
            secret, SECRET_ITEM_CREATE_REPLACE, cancel, nullptr);
        return item ? Result::ok : Result::unavailable;
    }) == Result::ok;
}

bool erase(const std::string& profile) {
    return find(profile, nullptr) != Result::unavailable;
}
} // namespace stain::keyring
