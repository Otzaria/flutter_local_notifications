#include <windows.h>  // <-- This must be the first Windows header
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Data.Xml.Dom.h>

#include <memory>
#include <vector>

#include "ffi_api.h"
#include "plugin.hpp"
#include "utils.hpp"

using winrt::Windows::Data::Xml::Dom::XmlDocument;

bool hasPackageIdentity() {
  if (!IsWindows8OrGreater()) return false;
  uint32_t length = 0;
  int error = GetCurrentPackageFullName(&length, nullptr);
  return error != APPMODEL_ERROR_NO_PACKAGE;
}

NativePlugin* createPlugin() { return new NativePlugin(); }

void disposePlugin(NativePlugin* plugin) { delete plugin; }

bool init(
  NativePlugin* plugin, char* appName, char* aumId, char* guid, char* iconPath, char* groupName,
  NativeNotificationCallback callback, NativeInitCallback onReady
) {
  // The caller's strings live in a Dart arena that is freed when this returns, so
  // everything the worker needs is copied before queueing.
  const string name(appName);
  const string aumid(aumId);
  const string clsid(guid);
  const string group(groupName);
  string icon;
  if (iconPath != nullptr) icon = string(iconPath);
  return plugin->worker.post([plugin, name, aumid, clsid, icon, group, callback, onReady] {
    try {
      if (plugin->registerApp(aumid, name, clsid, icon, callback)) {
        plugin->hasIdentity = hasPackageIdentity();
        plugin->aumid = winrt::to_hstring(aumid);
        plugin->group = winrt::to_hstring(group);
        plugin->notifier = plugin->hasIdentity
          ? ToastNotificationManager::CreateToastNotifier()
          : ToastNotificationManager::CreateToastNotifier(plugin->aumid);
        plugin->isReady = true;
      }
    } catch (...) {
      // Reported as a failure below, so the caller never waits forever.
    }
    try {
      if (!plugin->isReady) plugin->resetRegistration();
    } catch (...) {
      // onReady must still run, or the caller waits forever.
    }
    onReady(plugin->isReady);
  });
}

bool isValidXml(char* xml) {
  XmlDocument doc = XmlDocument();
  try {
    doc.LoadXml(winrt::to_hstring(xml));
    return true;
  } catch (winrt::hresult_error error) {
    return false;
  }
}

// Collects matches first: removing while iterating the scheduled view is unsafe.
// A null [tag] removes every scheduled toast.
static void removeScheduled(NativePlugin* plugin, const winrt::hstring* tag) {
  auto& notifier = plugin->notifier.value();
  std::vector<ScheduledToastNotification> matches;
  for (const auto notification : notifier.GetScheduledToastNotifications()) {
    if (tag == nullptr || notification.Tag() == *tag) {
      matches.push_back(notification);
    }
  }
  for (const auto& notification : matches) notifier.RemoveFromSchedule(notification);
}

bool showNotification(NativePlugin* plugin, int id, char* xml, NativeStringMap bindings) {
  // Parsing is local, so a malformed document is still reported to the caller.
  if (!isValidXml(xml)) return false;
  const string xmlCopy(xml);
  const auto bindingsCopy = copyMap(bindings);
  plugin->worker.post([plugin, id, xmlCopy, bindingsCopy] {
    if (!plugin->isReady) return;
    XmlDocument doc;
    try {
      doc.LoadXml(winrt::to_hstring(xmlCopy));
    } catch (winrt::hresult_error error) {
      return;
    }
    ToastNotification notification(doc);
    notification.Tag(winrt::to_hstring(id));
    if (!plugin->hasIdentity) notification.Group(plugin->group);
    notification.Data(dataFromPairs(bindingsCopy));
    plugin->notifier.value().Show(notification);
  });
  return true;
}

bool scheduleNotification(NativePlugin* plugin, int id, char* xml, int64_t time) {
  if (!isValidXml(xml)) return false;
  const string xmlCopy(xml);
  plugin->worker.post([plugin, id, xmlCopy, time] {
    if (!plugin->isReady) return;
    XmlDocument doc;
    try {
      doc.LoadXml(winrt::to_hstring(xmlCopy));
    } catch (winrt::hresult_error error) {
      return;
    }
    const auto tag = winrt::to_hstring(id);
    removeScheduled(plugin, &tag);
    const auto deliveryTime = winrt::clock::from_time_t(time);
    // The job may run late behind a stalled call, and AddToSchedule throws for a past time.
    if (deliveryTime <= winrt::clock::now()) {
      ToastNotification notification(doc);
      notification.Tag(tag);
      if (!plugin->hasIdentity) notification.Group(plugin->group);
      plugin->notifier.value().Show(notification);
      return;
    }
    ScheduledToastNotification notification(doc, deliveryTime);
    notification.Tag(tag);
    if (!plugin->hasIdentity) notification.Group(plugin->group);
    plugin->notifier.value().AddToSchedule(notification);
  });
  return true;
}

NativeUpdateResult updateNotification(NativePlugin* plugin, int id, NativeStringMap bindings) {
  NativeUpdateResult result = NativeUpdateResult::failed;
  plugin->worker.invoke([plugin, id, bindings, &result] {
    if (!plugin->isReady) return;
    const auto tag = winrt::to_hstring(id);
    const auto data = dataFromMap(bindings);
    const auto update = plugin->hasIdentity
      ? plugin->notifier.value().Update(data, tag)
      : plugin->notifier.value().Update(data, tag, plugin->group);
    result = static_cast<NativeUpdateResult>(update);
  });
  return result;
}

void cancelAll(NativePlugin* plugin) {
  plugin->worker.post([plugin] {
    if (!plugin->isReady) return;
    if (plugin->hasIdentity) {
      ToastNotificationManager::History().Clear();
    } else {
      ToastNotificationManager::History().Clear(plugin->aumid);
    }
    removeScheduled(plugin, nullptr);
  });
}

void cancelNotification(NativePlugin* plugin, int id) {
  plugin->worker.post([plugin, id] {
    if (!plugin->isReady) return;
    const auto tag = winrt::to_hstring(id);
    try {
      const auto history = ToastNotificationManager::History();
      if (plugin->hasIdentity)
        history.Remove(tag);
      else
        history.Remove(tag, plugin->group, plugin->aumid);
    } catch (winrt::hresult_error&) {
      // Toast not found
    }
    removeScheduled(plugin, &tag);
  });
}

// Returns the ID stored in a tag, or nothing if a different plugin wrote it
std::optional<int> idFromTag(const winrt::hstring& tag) {
  const auto tagStr = winrt::to_string(tag);
  try {
    size_t parsed = 0;
    const auto id = std::stoi(tagStr, &parsed);
    if (parsed != tagStr.size() || std::to_string(id) != tagStr) return std::nullopt;
    return id;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

// Publish the count and array together after enumeration succeeds.
template <typename Notifications>
static NativeNotificationDetails* copyNotificationIds(
  const Notifications& notifications, int& count
) {
  std::vector<int> ids;
  for (const auto& notification : notifications) {
    const auto id = idFromTag(notification.Tag());
    if (id) ids.push_back(*id);
  }
  if (ids.empty()) return nullptr;
  auto result = std::make_unique<NativeNotificationDetails[]>(ids.size());
  for (size_t index = 0; index < ids.size(); ++index) result[index].id = ids[index];
  count = static_cast<int>(ids.size());
  return result.release();
}

NativeNotificationDetails* getActiveNotifications(NativePlugin* plugin, int* size) {
  NativeNotificationDetails* out = nullptr;
  int count = 0;
  plugin->worker.invoke([plugin, &out, &count] {
    if (!plugin->isReady) return;
    const auto history = ToastNotificationManager::History();
    const auto active =
      plugin->hasIdentity ? history.GetHistory() : history.GetHistory(plugin->aumid);
    out = copyNotificationIds(active, count);
  });
  *size = count;
  return out;
}

NativeNotificationDetails* getPendingNotifications(NativePlugin* plugin, int* size) {
  NativeNotificationDetails* out = nullptr;
  int count = 0;
  plugin->worker.invoke([plugin, &out, &count] {
    if (!plugin->isReady) return;
    out = copyNotificationIds(plugin->notifier.value().GetScheduledToastNotifications(), count);
  });
  *size = count;
  return out;
}
