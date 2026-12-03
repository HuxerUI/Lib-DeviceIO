#include "../../../../../src/device_io_internal.h"

#include <huxerui/android/platform_registry.h>

#include <atomic>
#include <stdexcept>
#include <utility>

namespace huxerui::deviceio::detail {
namespace {

using Code = DeviceErrorCode;
using Entries = std::vector<DeviceEntry>;
using AccessResult = DeviceResult<void>;
using OpenResult = DeviceResult<std::unique_ptr<UsbBackend>>;
using android::LocalRef;

constexpr char bridge_name[] = "org.huxerui.lib.deviceio.UsbHostBridge";

enum PlatformStatus : jint { Granted, Waiting, Required, Denied, Disconnected, Unsupported, Io, RemovedDevice };

DeviceError AccessError(jint status) {
  switch (status) {
    case Required: return Error(Code::PermissionRequired, "Android requires USB access for this device");
    case Denied: return Error(Code::PermissionDenied, "Android USB access was denied");
    case Disconnected: return TerminalError(Code::Disconnected);
    case Unsupported: return Error(Code::Unsupported, "The Android device does not provide USB Host");
    default: return Error(Code::Io, "Android could not complete the USB operation");
  }
}

class Env final {
public:
  explicit Env(JavaVM* vm) : vm_(vm) {
    const jint attached = vm_->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6);
    if (attached == JNI_EDETACHED) detach_ = vm_->AttachCurrentThread(&env_, nullptr) == JNI_OK;
  }

  ~Env() { if (detach_) vm_->DetachCurrentThread(); }
  JNIEnv* Get() const noexcept { return env_; }

private:
  JavaVM* vm_;
  JNIEnv* env_ = nullptr;
  bool detach_ = false;
};

bool ClearException(JNIEnv* env) {
  if (!env->ExceptionCheck()) return false;
  env->ExceptionClear();
  return true;
}

void Require(JNIEnv* env, bool condition, const char* message) {
  if (ClearException(env) || !condition) throw std::runtime_error(message);
}

class JavaOwner final {
public:
  JavaOwner(JNIEnv* env, jobject object, jmethodID close) : close_(close) {
    env->GetJavaVM(&vm_);
    object_ = env->NewGlobalRef(object);
    Require(env, object_ != nullptr, "Could not retain the Android USB object");
  }

  ~JavaOwner() {
    const Env attached(vm_);
    if (auto* env = attached.Get()) {
      if (close_) {
        env->CallVoidMethod(object_, close_);
        ClearException(env);
      }
      env->DeleteGlobalRef(object_);
    }
  }

  jobject Get() const noexcept { return object_; }

private:
  JavaVM* vm_ = nullptr;
  jobject object_ = nullptr;
  jmethodID close_;
};

LocalRef<jclass> LoadBridge(JNIEnv* env, jobject context) {
  LocalRef<jclass> type(env, env->GetObjectClass(context));
  const auto get_loader = env->GetMethodID(type.Get(), "getClassLoader", "()Ljava/lang/ClassLoader;");
  Require(env, get_loader != nullptr, "Could not locate Android's application class loader");
  LocalRef<jobject> loader(env, env->CallObjectMethod(context, get_loader));
  Require(env, static_cast<bool>(loader), "Could not load Android's application class loader");
  LocalRef<jclass> loader_type(env, env->GetObjectClass(loader.Get()));
  const auto load = env->GetMethodID(loader_type.Get(), "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
  Require(env, load != nullptr, "Could not locate ClassLoader.loadClass");
  auto name = android::Utf8ToJavaString(env, bridge_name);
  LocalRef<jclass> bridge(env, static_cast<jclass>(env->CallObjectMethod(loader.Get(), load, name.Get())));
  Require(env, static_cast<bool>(bridge), "Lib-DeviceIO's Android package is missing UsbHostBridge");
  return bridge;
}

struct Attachment {
  std::string path;
  jlong number = 0;

  std::string Key() const { return "android-usb/" + path + "/" + std::to_string(number); }
};

class AndroidUsb;
std::mutex bridges_mutex;
std::map<jlong, std::weak_ptr<AndroidUsb>> bridges;
std::atomic<jlong> next_bridge{1};

void JNICALL Notify(JNIEnv* env, jclass, jlong bridge, jstring path, jlong attachment, jint status);

class AndroidUsb final : public UsbProvider, public std::enable_shared_from_this<AndroidUsb> {
public:
  explicit AndroidUsb(const android::PlatformEnv& host) : id_(next_bridge.fetch_add(1)) {
    auto* env = host.jni;
    env->GetJavaVM(&vm_);
    const auto type = LoadBridge(env, host.context);
    JNINativeMethod methods[] = {
        {const_cast<char*>("notifyPlatform"), const_cast<char*>("(JLjava/lang/String;JI)V"),
         reinterpret_cast<void*>(Notify)},
    };
    Require(env, env->RegisterNatives(type.Get(), methods, 1) == JNI_OK, "Could not register the USB platform callback");
    const auto method = [&](const char* name, const char* signature) {
      const auto id = env->GetMethodID(type.Get(), name, signature);
      Require(env, id != nullptr, "Lib-DeviceIO's Android USB bridge has an incompatible signature");
      return id;
    };
    const auto constructor = method("<init>", "(Landroid/content/Context;J)V");
    const auto close = method("close", "()V");
    enumerate_ = method("enumerate", "()[Lorg/huxerui/lib/deviceio/UsbHostBridge$DeviceRecord;");
    access_ = method("access", "(Ljava/lang/String;J)I");
    request_access_ = method("requestAccess", "(Ljava/lang/String;J)I");
    open_ = method("open", "(Ljava/lang/String;J)Landroid/hardware/usb/UsbDeviceConnection;");
    LocalRef<jobject> bridge(env, env->NewObject(type.Get(), constructor, host.context, id_));
    Require(env, static_cast<bool>(bridge), "Could not initialize the Android USB service");
    bridge_ = std::make_unique<JavaOwner>(env, bridge.Get(), close);
  }

  ~AndroidUsb() override {
    {
      std::lock_guard lock(bridges_mutex);
      bridges.erase(id_);
    }
    for (auto& [key, access] : permissions_) {
      for (const auto& completion : access) completion.Complete(AccessResult::Failure(TerminalError(Code::Closed)));
    }
  }

  void Activate() {
    std::lock_guard lock(bridges_mutex);
    bridges.emplace(id_, weak_from_this());
  }

  void ObserveRemoval(Removed callback) override { removed_ = std::move(callback); }

  Task<DeviceResult<Entries>> Enumerate() override {
    co_return Discover(false);
  }

  Task<DeviceResult<Entries>> EnumerateSerial() override {
    co_return Discover(true);
  }

  Task<AccessResult> RequestAccess(DeviceEntry entry) override {
    return AwaitCallback<AccessResult>(
        [self = shared_from_this(), candidate = std::static_pointer_cast<Attachment>(entry.platform)]
        (CallbackCompletion<AccessResult> complete) -> std::function<void()> {
          const auto key = candidate->Key();
          auto& pending = self->permissions_[key];
          if (!pending.empty()) {
            pending.push_back(complete);
            return {};
          }
          pending.push_back(complete);
          const Env attached(self->vm_);
          auto* env = attached.Get();
          auto path = android::Utf8ToJavaString(env, candidate->path);
          const jint status = env->CallIntMethod(self->bridge_->Get(), self->request_access_, path.Get(), candidate->number);
          if (ClearException(env)) {
            self->Resolve(key, Io);
          } else if (status != Waiting) {
            self->Resolve(key, status);
          }
          // UsbManager owns the prompt. Its shared request remains registered until a response or device removal.
          return {};
        });
  }

  Task<OpenResult> Open(DeviceEntry entry, std::shared_ptr<void> reservation) override {
    std::shared_ptr<JavaOwner> owner;
    int fd = -1;
    // Keep JNI local references in the current platform callback.
    {
      const auto candidate = std::static_pointer_cast<Attachment>(entry.platform);
      const Env attached(vm_);
      auto* env = attached.Get();
      auto path = android::Utf8ToJavaString(env, candidate->path);
      const auto status = [&] {
        const jint value = env->CallIntMethod(bridge_->Get(), access_, path.Get(), candidate->number);
        return ClearException(env) ? static_cast<jint>(Io) : value;
      };
      const jint before = status();
      if (before != Granted) co_return OpenResult::Failure(AccessError(before));
      LocalRef<jobject> connection(env, env->CallObjectMethod(bridge_->Get(), open_, path.Get(), candidate->number));
      if (ClearException(env)) co_return OpenResult::Failure(AccessError(Denied));
      if (!connection) co_return OpenResult::Failure(AccessError(status()));

      LocalRef<jclass> type(env, env->GetObjectClass(connection.Get()));
      const auto close = env->GetMethodID(type.Get(), "close", "()V");
      const auto descriptor = env->GetMethodID(type.Get(), "getFileDescriptor", "()I");
      Require(env, close && descriptor, "Android UsbDeviceConnection does not expose a file descriptor");
      try {
        owner = std::make_shared<JavaOwner>(env, connection.Get(), close);
      } catch (...) {
        env->CallVoidMethod(connection.Get(), close);
        ClearException(env);
        throw;
      }
      fd = env->CallIntMethod(connection.Get(), descriptor);
      if (ClearException(env) || fd < 0) co_return OpenResult::Failure(AccessError(Io));
    }

    co_return co_await RunWorker(
        [](int descriptor, std::shared_ptr<void> connection, std::shared_ptr<void> held) {
          return WrapUsbDevice(MakeUsbPlatform(false), descriptor, std::move(connection), std::move(held));
        }, fd, std::move(owner), std::move(reservation));
  }

  void OnResult(Attachment attachment, jint status) {
    const auto key = attachment.Key();
    if (status == RemovedDevice) {
      if (removed_) removed_(key);
      status = Disconnected;
    }
    Resolve(key, status);
  }

private:
  DeviceResult<Entries> Discover(bool serial) {
    const Env attached(vm_);
    auto* env = attached.Get();
    LocalRef<jobjectArray> records(env, static_cast<jobjectArray>(env->CallObjectMethod(bridge_->Get(), enumerate_)));
    if (ClearException(env)) return DeviceResult<Entries>::Failure(AccessError(Io));
    if (!records) return DeviceResult<Entries>::Failure(AccessError(Unsupported));
    Entries entries;
    const auto count = env->GetArrayLength(records.Get());
    for (jsize i = 0; i < count; ++i) {
      LocalRef<jobject> record(env, env->GetObjectArrayElement(records.Get(), i));
      LocalRef<jclass> type(env, env->GetObjectClass(record.Get()));
      const auto field = [&](const char* name, const char* signature) {
        const auto id = env->GetFieldID(type.Get(), name, signature);
        Require(env, id != nullptr, "Android USB device metadata has an incompatible signature");
        return id;
      };
      const auto string = [&](const char* name) {
        LocalRef<jstring> value(env, static_cast<jstring>(env->GetObjectField(record.Get(), field(name, "Ljava/lang/String;"))));
        return value ? android::JavaStringToUtf8(env, value.Get()) : std::string{};
      };
      auto candidate = std::make_shared<Attachment>(
          Attachment{string("path"), env->GetLongField(record.Get(), field("attachment", "J"))});
      const auto key = candidate->Key();
      const auto vendor = static_cast<std::uint16_t>(env->GetIntField(record.Get(), field("vendorId", "I")));
      const auto product = static_cast<std::uint16_t>(env->GetIntField(record.Get(), field("productId", "I")));
      auto name = string("name");
      if (name.empty()) name = candidate->path;
      if (!serial) {
        entries.push_back({key, std::move(name), vendor, product, {}, key, candidate});
        continue;
      }
      LocalRef<jintArray> interfaces(env, static_cast<jintArray>(env->GetObjectField(record.Get(), field("acmInterfaces", "[I"))));
      std::vector<jint> numbers(env->GetArrayLength(interfaces.Get()));
      if (!numbers.empty()) env->GetIntArrayRegion(interfaces.Get(), 0, static_cast<jsize>(numbers.size()), numbers.data());
      if (ClearException(env)) return DeviceResult<Entries>::Failure(AccessError(Io));
      for (const auto number : numbers) {
        const auto suffix = std::to_string(number);
        entries.push_back({key + "/" + suffix, name + " (interface " + suffix + ")", vendor, product,
                          static_cast<std::uint8_t>(number), key, candidate});
      }
    }
    return DeviceResult<Entries>::Success(std::move(entries));
  }

  void Resolve(const std::string& key, jint status) {
    auto found = permissions_.extract(key);
    if (found.empty()) return;
    for (const auto& complete : found.mapped()) {
      if (status == Granted) {
        complete.Complete(AccessResult::Success());
      } else {
        complete.Complete(AccessResult::Failure(AccessError(status)));
      }
    }
  }

  jlong id_;
  JavaVM* vm_ = nullptr;
  std::unique_ptr<JavaOwner> bridge_;
  jmethodID enumerate_ = nullptr;
  jmethodID access_ = nullptr;
  jmethodID request_access_ = nullptr;
  jmethodID open_ = nullptr;
  std::map<std::string, std::vector<CallbackCompletion<AccessResult>>> permissions_;
  Removed removed_;
};

void JNICALL Notify(JNIEnv* env, jclass, jlong bridge, jstring path, jlong attachment, jint status) {
  try {
    std::shared_ptr<AndroidUsb> owner;
    {
      std::lock_guard lock(bridges_mutex);
      if (const auto found = bridges.find(bridge); found != bridges.end()) owner = found->second.lock();
    }
    if (owner && path) owner->OnResult({android::JavaStringToUtf8(env, path), attachment}, status);
  } catch (...) {
    ClearException(env);
  }
}

} // namespace

void RegisterUsbFactory(ApplicationContext& context) {
  context.RegisterPlatformModule<std::shared_ptr<UsbProvider>>(usb_provider_type, [](Runtime& runtime)
                                                                 -> std::shared_ptr<UsbProvider> {
    auto platform = std::make_shared<AndroidUsb>(android::GetPlatformEnv(runtime));
    platform->Activate();
    return platform;
  });
}

} // namespace deviceio::detail
