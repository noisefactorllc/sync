#include "../test_harness.hpp"

#include <sync/camera/frame_ring.hpp>
#include <sync/camera/nv12.hpp>
#include <sync/daemon_metrics.hpp>
#include <sync/platform/camera_identity.hpp>
#include <sync/platform/linux_camera_sink.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

namespace camera = noisefactor::sync::camera;

struct PosixShmReaderMapping {
  int fd = -1;
  void* view = nullptr;
  std::size_t size = 0;
  std::string path;

  explicit PosixShmReaderMapping(std::string_view file_path) : path(file_path) {
    size = camera::frame_ring_bytes();
    fd = ::open(path.c_str(), O_RDWR);
    if (fd >= 0) {
      view = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (view == MAP_FAILED) {
        view = nullptr;
        ::close(fd);
        fd = -1;
      }
    }
  }

  ~PosixShmReaderMapping() {
    if (view != nullptr) ::munmap(view, size);
    if (fd >= 0) ::close(fd);
  }

  [[nodiscard]] bool valid() const noexcept { return view != nullptr; }

  [[nodiscard]] std::span<std::byte> mapping() noexcept {
    return {static_cast<std::byte*>(view), size};
  }

  PosixShmReaderMapping(const PosixShmReaderMapping&) = delete;
  PosixShmReaderMapping& operator=(const PosixShmReaderMapping&) = delete;
};

auto test_temp_path() -> std::string {
  static std::atomic<std::uint64_t> counter{0};
  const auto id = counter.fetch_add(1, std::memory_order_relaxed);
  return "/tmp/sync_test_linux_camera_shm_" + std::to_string(::getpid()) + "_" +
         std::to_string(id) + ".frames";
}

std::atomic<bool> wall_clock_enabled{true};

std::uint64_t controlled_clock_ms() noexcept {
  if (!wall_clock_enabled.load(std::memory_order_relaxed)) return 0;
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

// Paced-clock harness for the live-write schedule regression. The test owns
// this fake monotonic clock; a ticker thread advances it by exactly one
// tenth of the real time that passed since its previous tick, and
// write_frame consumes scripted fake time, so the writer's wait_for
// durations line up with the fake timeline it reads. Running the fake
// timeline ten times slower than the real one divides scheduler noise
// from a loaded shared host by ten in fake units, which keeps that noise
// far inside the regression's margins.
std::atomic<std::uint64_t> paced_clock_now_us{10'000'000};
std::atomic<bool> paced_clock_running{false};

std::uint64_t paced_clock_ms() noexcept {
  return paced_clock_now_us.load(std::memory_order_relaxed) / 1000U;
}

class DeviceOps final : public camera::LinuxCameraDeviceOps {
 public:
  DeviceOps() {
    std::copy_n("v4l2 loopback", 13, capabilities.driver);
    std::copy_n("Sync Camera", 11, capabilities.card);
    capabilities.capabilities = V4L2_CAP_VIDEO_OUTPUT | V4L2_CAP_READWRITE |
                                V4L2_CAP_EXT_PIX_FORMAT;
  }

  auto enumerate(std::span<std::array<char, 64>> output) noexcept
      -> std::size_t override {
    if (!discoverable) return 0;
    constexpr std::string_view path = "/dev/video9";
    std::copy(path.begin(), path.end(), output[0].begin());
    return 1;
  }
  auto open_no_follow(std::string_view) noexcept -> int override {
    std::lock_guard lock(mutex);
    ++open_calls;
    if (!discoverable) {
      errno = ENOENT;
      return -1;
    }
    return next_descriptor++;
  }
  auto validate_character_device(int) noexcept -> bool override {
    return character_device;
  }
  auto query_capabilities(int, v4l2_capability& output) noexcept
      -> int override {
    output = capabilities;
    return query_result;
  }
  auto set_nv12_format(int, v4l2_format& format) noexcept -> int override {
    if (format_result < 0) {
      errno = EINVAL;
      return -1;
    }
    format.fmt.pix.width = camera::kCanvas.width;
    format.fmt.pix.height = camera::kCanvas.height;
    format.fmt.pix.pixelformat = V4L2_PIX_FMT_NV12;
    format.fmt.pix.bytesperline = camera::kCanvas.width;
    format.fmt.pix.sizeimage = static_cast<std::uint32_t>(camera::nv12_size_bytes(
        camera::kCanvas.width, camera::kCanvas.height, camera::kCanvas.width));
    return 0;
  }
  auto set_frame_rate(int, v4l2_streamparm&) noexcept -> int override {
    return 0;
  }
  auto write_frame(int, std::span<const std::byte> frame) noexcept
      -> std::pair<std::ptrdiff_t, std::int32_t> override {
    std::unique_lock lock(mutex);
    ++write_calls;
    if (paced) {
      // Record the scheduled start on the fake timeline, then consume the
      // scripted write duration so the writer's completion reading includes
      // it, exactly as a real device write would.
      write_start_ms.push_back(
          paced_clock_now_us.load(std::memory_order_relaxed) / 1000U);
      paced_clock_now_us.fetch_add(write_duration_ms * 1000U,
                                   std::memory_order_relaxed);
    }
    if (hold_first && write_calls == 1) {
      first_entered = true;
      condition.notify_all();
      condition.wait(lock, [&] { return release_first; });
    }
    const auto result = scripted.empty()
                            ? std::pair{static_cast<std::ptrdiff_t>(frame.size()),
                                        std::int32_t{0}}
                            : scripted.front();
    if (!scripted.empty()) scripted.erase(scripted.begin());
    if (result.first == static_cast<std::ptrdiff_t>(frame.size())) {
      written_first_bytes.push_back(frame.front());
    }
    condition.notify_all();
    return result;
  }
  void close_descriptor(int descriptor) noexcept override {
    std::lock_guard lock(mutex);
    closed.push_back(descriptor);
  }

  bool wait_for_first() {
    std::unique_lock lock(mutex);
    return condition.wait_for(lock, std::chrono::seconds(2),
                              [&] { return first_entered; });
  }
  bool wait_for_writes(unsigned count) {
    std::unique_lock lock(mutex);
    return condition.wait_for(lock, std::chrono::seconds(3),
                              [&] { return write_calls >= count; });
  }
  std::vector<std::uint64_t> copy_write_starts() {
    std::lock_guard lock(mutex);
    return write_start_ms;
  }
  void release() {
    std::lock_guard lock(mutex);
    release_first = true;
    condition.notify_all();
  }

  std::mutex mutex;
  std::condition_variable condition;
  bool discoverable = true;
  bool character_device = true;
  int query_result = 0;
  int format_result = 0;
  v4l2_capability capabilities{};
  bool hold_first = false;
  bool first_entered = false;
  bool release_first = false;
  bool paced = false;
  std::uint64_t write_duration_ms = 0;
  std::vector<std::uint64_t> write_start_ms;
  int next_descriptor = 20;
  unsigned open_calls = 0;
  unsigned write_calls = 0;
  std::vector<int> closed;
  std::vector<std::byte> written_first_bytes;
  std::vector<std::pair<std::ptrdiff_t, std::int32_t>> scripted;
};

class HealthObserver {
 public:
  static void changed(void* context, bool healthy,
                      camera::CameraSinkUnavailableReason,
                      std::int32_t) noexcept {
    auto& observer = *static_cast<HealthObserver*>(context);
    {
      std::lock_guard lock(observer.mutex);
      observer.states.push_back(healthy);
    }
    observer.condition.notify_all();
  }

  bool wait_for_recovery() {
    std::unique_lock lock(mutex);
    return condition.wait_for(lock, std::chrono::seconds(3), [&] {
      bool saw_unhealthy = false;
      for (const bool healthy : states) {
        if (!healthy) saw_unhealthy = true;
        if (saw_unhealthy && healthy) return true;
      }
      return false;
    });
  }

 private:
  std::mutex mutex;
  std::condition_variable condition;
  std::vector<bool> states;
};

std::vector<std::byte> frame(std::byte blue) {
  const std::size_t stride =
      static_cast<std::size_t>(camera::kCanvas.width) * 4U;
  std::vector<std::byte> value(stride * camera::kCanvas.height);
  for (std::size_t index = 0; index < value.size(); index += 4) {
    value[index] = blue;
    value[index + 1] = std::byte{0};
    value[index + 2] = std::byte{0};
    value[index + 3] = std::byte{0xff};
  }
  return value;
}

camera::CameraSinkFrame sink_frame(const std::vector<std::byte>& bytes) {
  return {.width = camera::kCanvas.width,
          .height = camera::kCanvas.height,
          .row_stride = static_cast<std::size_t>(camera::kCanvas.width) * 4U,
          .bgra = bytes,
          .presentation_time_us = 1};
}

}  // namespace

SYNC_TEST(linux_camera_sink_maps_initialization_failures_and_closes_once) {
  DeviceOps missing;
  missing.discoverable = false;
  camera::LinuxCameraSink missing_sink({.device_operations = &missing});
  SYNC_REQUIRE(!missing_sink.available());
  SYNC_REQUIRE(missing_sink.unavailable_reason() ==
               camera::CameraSinkUnavailableReason::DeviceNotFound);

  DeviceOps denied;
  denied.discoverable = false;
  camera::LinuxCameraSink denied_sink(
      {.device_path = "/dev/video9", .device_operations = &denied});
  SYNC_REQUIRE(denied_sink.unavailable_reason() ==
               camera::CameraSinkUnavailableReason::DeviceNotFound);

  DeviceOps valid;
  {
    camera::LinuxCameraSink sink({.device_operations = &valid});
    SYNC_REQUIRE(sink.available());
    SYNC_REQUIRE(sink.healthy());
    SYNC_REQUIRE(sink.device_path() == "/dev/video9");
  }
  SYNC_REQUIRE(valid.closed.size() == 1);
}

SYNC_TEST(linux_camera_sink_keeps_only_the_newest_complete_queued_frame) {
  DeviceOps operations;
  operations.hold_first = true;
  wall_clock_enabled.store(false, std::memory_order_relaxed);
  noisefactor::sync::DaemonMetrics metrics;
  const auto a = frame(std::byte{0x10});
  const auto b = frame(std::byte{0x80});
  const auto c = frame(std::byte{0xf0});
  camera::LinuxCameraSink sink({.device_operations = &operations,
                                .metrics = &metrics,
                                .clock_ms = controlled_clock_ms});
  SYNC_REQUIRE(sink.submit(sink_frame(a)) == camera::CameraSinkSubmit::Accepted);
  SYNC_REQUIRE(operations.wait_for_first());
  SYNC_REQUIRE(sink.submit(sink_frame(b)) == camera::CameraSinkSubmit::Accepted);
  SYNC_REQUIRE(sink.submit(sink_frame(c)) == camera::CameraSinkSubmit::Accepted);
  wall_clock_enabled.store(true, std::memory_order_relaxed);
  operations.release();
  SYNC_REQUIRE(operations.wait_for_writes(2));
  const auto snapshot = metrics.snapshot();
  SYNC_REQUIRE(snapshot.camera_queue_replacements == 1);
  SYNC_REQUIRE(snapshot.camera_driving_frames == 3);
  SYNC_REQUIRE(operations.written_first_bytes.size() >= 2);
  SYNC_REQUIRE(operations.written_first_bytes[0] !=
               operations.written_first_bytes[1]);
}

SYNC_TEST(linux_camera_sink_isolates_backpressure_and_recovers_device_loss) {
  DeviceOps operations;
  operations.hold_first = true;
  wall_clock_enabled.store(false, std::memory_order_relaxed);
  const auto size = static_cast<std::ptrdiff_t>(camera::nv12_size_bytes(
      camera::kCanvas.width, camera::kCanvas.height, camera::kCanvas.width));
  operations.scripted = {{-1, EAGAIN}, {-1, ENODEV}, {size, 0}};
  noisefactor::sync::DaemonMetrics metrics;
  HealthObserver health;
  const auto bytes = frame(std::byte{0x44});
  camera::LinuxCameraSink sink(
      {.device_operations = &operations,
       .metrics = &metrics,
       .clock_ms = controlled_clock_ms,
       .health_changed = HealthObserver::changed,
       .health_context = &health});
  SYNC_REQUIRE(sink.submit(sink_frame(bytes)) == camera::CameraSinkSubmit::Accepted);
  SYNC_REQUIRE(operations.wait_for_first());
  SYNC_REQUIRE(sink.submit(sink_frame(bytes)) == camera::CameraSinkSubmit::Accepted);
  wall_clock_enabled.store(true, std::memory_order_relaxed);
  operations.release();
  SYNC_REQUIRE(operations.wait_for_writes(2));
  SYNC_REQUIRE(health.wait_for_recovery());
  SYNC_REQUIRE(sink.healthy());
  SYNC_REQUIRE(operations.open_calls >= 2);
  const auto snapshot = metrics.snapshot();
  SYNC_REQUIRE(snapshot.camera_backpressure_drops >= 1);
  SYNC_REQUIRE(snapshot.camera_write_failures >= 1);
  SYNC_REQUIRE(snapshot.camera_reopen_attempts >= 1);
}

SYNC_TEST(linux_camera_unavailability_formats_errno_not_osstatus) {
  const std::string text = camera::describe_unavailability(
      camera::CameraSinkUnavailableReason::DevicePermissionDenied, EACCES);
  SYNC_REQUIRE(text.find("errno 13") != std::string::npos);
  SYNC_REQUIRE(text.find("OSStatus") == std::string::npos);
}

SYNC_TEST(linux_camera_sink_survives_asymmetric_v4l2_disconnect_while_shm_consumer_remains_active) {
  const auto shm_file = test_temp_path();
  DeviceOps operations;
  operations.hold_first = true;
  wall_clock_enabled.store(false, std::memory_order_relaxed);
  const auto size = static_cast<std::ptrdiff_t>(camera::nv12_size_bytes(
      camera::kCanvas.width, camera::kCanvas.height, camera::kCanvas.width));
  operations.scripted = {{-1, ENODEV}, {size, 0}};
  noisefactor::sync::DaemonMetrics metrics;
  HealthObserver health;

  camera::LinuxCameraSink sink({
      .shm_path = shm_file,
      .enable_shm = true,
      .device_operations = &operations,
      .metrics = &metrics,
      .clock_ms = controlled_clock_ms,
      .health_changed = HealthObserver::changed,
      .health_context = &health,
  });

  SYNC_REQUIRE(sink.available());
  SYNC_REQUIRE(sink.healthy());

  PosixShmReaderMapping shm(shm_file);
  SYNC_REQUIRE(shm.valid());
  camera::FrameRingReader reader(shm.mapping());

  // Mark demand from the SHM reader
  reader.record_demand(camera::camera_clock_us());

  const auto frame1 = frame(std::byte{0x11});
  const auto frame2 = frame(std::byte{0x22});
  const auto frame3 = frame(std::byte{0x33});

  // Submit frame 1: accepted by both SHM and queued to V4L2
  SYNC_REQUIRE(sink.submit(sink_frame(frame1)) == camera::CameraSinkSubmit::Accepted);
  SYNC_REQUIRE(operations.wait_for_first());

  // Release V4L2 background thread to encounter ENODEV
  wall_clock_enabled.store(true, std::memory_order_relaxed);
  operations.release();
  SYNC_REQUIRE(operations.wait_for_writes(1));

  // While V4L2 encountered device loss, SHM consumer remains completely active and unblocked
  reader.record_demand(camera::camera_clock_us());
  SYNC_REQUIRE(sink.submit(sink_frame(frame2)) == camera::CameraSinkSubmit::Accepted);
  reader.record_demand(camera::camera_clock_us());
  SYNC_REQUIRE(sink.submit(sink_frame(frame3)) == camera::CameraSinkSubmit::Accepted);

  // The SHM reader reads the latest frame despite V4L2 failure
  const std::size_t stride = static_cast<std::size_t>(camera::kCanvas.width) * 4U;
  std::vector<std::byte> read_buf(stride * camera::kCanvas.height);
  std::uint64_t pts = 0;
  SYNC_REQUIRE(reader.read(read_buf, stride, pts));
  SYNC_REQUIRE(read_buf[0] == std::byte{0x33});

  // Wait for V4L2 to recover
  SYNC_REQUIRE(health.wait_for_recovery());
  SYNC_REQUIRE(sink.healthy());

  // Submit frame 4: both consumers receive it
  const auto frame4 = frame(std::byte{0x44});
  reader.record_demand(camera::camera_clock_us());
  SYNC_REQUIRE(sink.submit(sink_frame(frame4)) == camera::CameraSinkSubmit::Accepted);
  SYNC_REQUIRE(reader.read(read_buf, stride, pts));
  SYNC_REQUIRE(read_buf[0] == std::byte{0x44});
  SYNC_REQUIRE(operations.wait_for_writes(2));

  SYNC_REQUIRE(operations.open_calls >= 2);
}

SYNC_TEST(linux_camera_sink_publishes_a_padded_source_to_shared_memory_row_by_row) {
  const auto shm_file = test_temp_path();
  DeviceOps operations;
  noisefactor::sync::DaemonMetrics metrics;
  HealthObserver health;
  camera::LinuxCameraSink sink({
      .shm_path = shm_file,
      .enable_shm = true,
      .device_operations = &operations,
      .metrics = &metrics,
      .clock_ms = controlled_clock_ms,
      .health_changed = HealthObserver::changed,
      .health_context = &health,
  });
  SYNC_REQUIRE(sink.available());
  PosixShmReaderMapping shm(shm_file);
  SYNC_REQUIRE(shm.valid());
  camera::FrameRingReader reader(shm.mapping());
  reader.record_demand(camera::camera_clock_us());

  const std::size_t packed_stride = static_cast<std::size_t>(camera::kCanvas.width) * 4U;
  const std::size_t padded_stride = packed_stride + 64U;
  const auto packed = frame(std::byte{0x2A});
  std::vector<std::byte> padded(padded_stride * camera::kCanvas.height, std::byte{0xEE});
  for (std::uint32_t row = 0; row < camera::kCanvas.height; ++row) {
    std::memcpy(padded.data() + static_cast<std::size_t>(row) * padded_stride,
                packed.data() + static_cast<std::size_t>(row) * packed_stride, packed_stride);
  }
  const camera::CameraSinkFrame padded_frame{
      .width = camera::kCanvas.width,
      .height = camera::kCanvas.height,
      .row_stride = padded_stride,
      .bgra = padded,
      .presentation_time_us = 7,
  };
  SYNC_REQUIRE(sink.submit(padded_frame) == camera::CameraSinkSubmit::Accepted);
  std::vector<std::byte> read_buf(packed_stride * camera::kCanvas.height);
  std::uint64_t presentation = 0;
  SYNC_REQUIRE(reader.read(read_buf, packed_stride, presentation));
  SYNC_REQUIRE(presentation == 7);
  SYNC_REQUIRE(std::memcmp(read_buf.data(), packed.data(), packed.size()) == 0);
  SYNC_REQUIRE(operations.wait_for_writes(1));
}

SYNC_TEST(linux_camera_sink_survives_asymmetric_shm_disconnect_while_v4l2_consumer_remains_active) {
  const auto shm_file = test_temp_path();
  DeviceOps operations;
  wall_clock_enabled.store(true, std::memory_order_relaxed);
  noisefactor::sync::DaemonMetrics metrics;

  camera::LinuxCameraSink sink({
      .shm_path = shm_file,
      .enable_shm = true,
      .device_operations = &operations,
      .metrics = &metrics,
  });

  SYNC_REQUIRE(sink.available());
  SYNC_REQUIRE(sink.healthy());

  PosixShmReaderMapping shm(shm_file);
  SYNC_REQUIRE(shm.valid());
  camera::FrameRingReader reader(shm.mapping());

  // Assert demand initially
  reader.record_demand(camera::camera_clock_us());

  const auto frame1 = frame(std::byte{0xaa});
  SYNC_REQUIRE(sink.submit(sink_frame(frame1)) == camera::CameraSinkSubmit::Accepted);
  SYNC_REQUIRE(operations.wait_for_writes(1));

  const std::size_t stride = static_cast<std::size_t>(camera::kCanvas.width) * 4U;
  std::vector<std::byte> read_buf(stride * camera::kCanvas.height);
  std::uint64_t pts = 0;
  SYNC_REQUIRE(reader.read(read_buf, stride, pts));
  SYNC_REQUIRE(read_buf[0] == std::byte{0xaa});

  // Disconnect SHM consumer: set last_demand_us in ring header to 1 so demand expires
  auto* header = reinterpret_cast<camera::FrameRingHeader*>(shm.mapping().data());
  header->last_demand_us.store(1, std::memory_order_release);

  // Submit frames with expired SHM consumer: V4L2 continues receiving frames at 60 Hz
  const auto frame2 = frame(std::byte{0xbb});
  const auto frame3 = frame(std::byte{0xcc});
  SYNC_REQUIRE(sink.submit(sink_frame(frame2)) == camera::CameraSinkSubmit::Accepted);
  SYNC_REQUIRE(sink.submit(sink_frame(frame3)) == camera::CameraSinkSubmit::Accepted);
  SYNC_REQUIRE(operations.wait_for_writes(3));

  // SHM consumer reconnects by reasserting demand
  reader.record_demand(camera::camera_clock_us());
  const auto frame4 = frame(std::byte{0xdd});
  SYNC_REQUIRE(sink.submit(sink_frame(frame4)) == camera::CameraSinkSubmit::Accepted);
  SYNC_REQUIRE(operations.wait_for_writes(4));
  SYNC_REQUIRE(reader.read(read_buf, stride, pts));
  SYNC_REQUIRE(read_buf[0] == std::byte{0xdd});
}

SYNC_TEST(linux_camera_sink_asymmetric_zero_copy_submit_written_survives_consumer_disconnect_and_reconnect) {
  const auto shm_file = test_temp_path();
  DeviceOps operations;
  wall_clock_enabled.store(true, std::memory_order_relaxed);

  camera::LinuxCameraSink sink({
      .shm_path = shm_file,
      .enable_shm = true,
      .device_operations = &operations,
  });

  SYNC_REQUIRE(sink.available());

  PosixShmReaderMapping shm(shm_file);
  SYNC_REQUIRE(shm.valid());
  camera::FrameRingReader reader(shm.mapping());

  auto* header = reinterpret_cast<camera::FrameRingHeader*>(shm.mapping().data());

  struct RenderCtx {
    std::byte pattern{0};
  };

  const auto direct_writer = [](void* ctx, std::span<std::byte> dest, std::size_t) noexcept -> bool {
    auto& r = *static_cast<RenderCtx*>(ctx);
    std::fill(dest.begin(), dest.end(), r.pattern);
    return true;
  };

  // Scenario A: When SHM has no demand and only V4L2 is active, submit_written returns Unsupported
  header->last_demand_us.store(1, std::memory_order_release);
  RenderCtx ctx{std::byte{0x10}};
  SYNC_REQUIRE(sink.submit_written(direct_writer, &ctx, 100) ==
               camera::CameraSinkWrite::Unsupported);

  // Scenario B: Dual active (both SHM demand active and V4L2 healthy)
  reader.record_demand(camera::camera_clock_us());
  ctx.pattern = std::byte{0x77};
  SYNC_REQUIRE(sink.submit_written(direct_writer, &ctx, 200) ==
               camera::CameraSinkWrite::Accepted);
  SYNC_REQUIRE(operations.wait_for_writes(1));

  const std::size_t stride = static_cast<std::size_t>(camera::kCanvas.width) * 4U;
  std::vector<std::byte> read_buf(stride * camera::kCanvas.height);
  std::uint64_t pts = 0;
  SYNC_REQUIRE(reader.read(read_buf, stride, pts));
  SYNC_REQUIRE(read_buf[0] == std::byte{0x77});

  // Scenario C: V4L2 disconnected (write failure / device removed), but SHM active
  operations.discoverable = false;
  operations.scripted = {{-1, ENODEV}};

  // Submit normal frame to trigger ENODEV on V4L2
  const auto kick = frame(std::byte{0x99});
  sink.submit(sink_frame(kick));
  SYNC_REQUIRE(operations.wait_for_writes(2));

  // Wait for V4L2 health state to drop
  for (int i = 0; i < 50 && sink.healthy(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  SYNC_REQUIRE(!sink.healthy());

  // Now V4L2 is unhealthy and unrecoverable (discoverable=false), but SHM is still active:
  // submit_written writes directly to SHM without needing NV12 conversion
  ctx.pattern = std::byte{0x88};
  reader.record_demand(camera::camera_clock_us());
  SYNC_REQUIRE(sink.submit_written(direct_writer, &ctx, 300) ==
               camera::CameraSinkWrite::Accepted);
  SYNC_REQUIRE(reader.read(read_buf, stride, pts));
  SYNC_REQUIRE(read_buf[0] == std::byte{0x88});
}

SYNC_TEST(linux_camera_concurrent_multi_reader_shm_and_v4l2_seqlock_consistency) {
  const auto shm_file = test_temp_path();
  DeviceOps operations;
  wall_clock_enabled.store(true, std::memory_order_relaxed);

  camera::LinuxCameraSink sink({
      .shm_path = shm_file,
      .enable_shm = true,
      .device_operations = &operations,
  });

  SYNC_REQUIRE(sink.available());

  PosixShmReaderMapping shm1(shm_file);
  PosixShmReaderMapping shm2(shm_file);
  PosixShmReaderMapping shm3(shm_file);
  SYNC_REQUIRE(shm1.valid());
  SYNC_REQUIRE(shm2.valid());
  SYNC_REQUIRE(shm3.valid());

  std::atomic<bool> producer_done{false};
  std::atomic<std::size_t> r1_successes{0};
  std::atomic<std::size_t> r2_successes{0};
  std::atomic<std::size_t> r3_successes{0};
  std::atomic<bool> consistency_violation{false};

  const std::size_t stride = static_cast<std::size_t>(camera::kCanvas.width) * 4U;

  auto reader_worker = [&](PosixShmReaderMapping& mapping,
                           std::atomic<std::size_t>& counter) {
    camera::FrameRingReader reader(mapping.mapping());
    std::vector<std::byte> buffer(stride * camera::kCanvas.height);
    std::uint64_t worker_pts = 0;

    while (!producer_done.load(std::memory_order_relaxed)) {
      reader.record_demand(camera::camera_clock_us());
      if (reader.read(buffer, stride, worker_pts)) {
        counter.fetch_add(1, std::memory_order_relaxed);
        // Verify buffer consistency across entire frame (no torn read)
        const std::byte sample = buffer[0];
        const std::byte mid = buffer[buffer.size() / 2];
        const std::byte end = buffer[buffer.size() - 4];
        if (sample != mid || sample != end) {
          consistency_violation.store(true, std::memory_order_release);
        }
      }
      std::this_thread::yield();
    }
  };

  std::thread t1([&] { reader_worker(shm1, r1_successes); });
  std::thread t2([&] { reader_worker(shm2, r2_successes); });
  std::thread t3([&] { reader_worker(shm3, r3_successes); });

  for (unsigned i = 1; i <= 60; ++i) {
    const std::byte b = static_cast<std::byte>(i & 0x7f);
    const auto f = frame(b);
    sink.submit(sink_frame(f));
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

  producer_done.store(true, std::memory_order_release);
  t1.join();
  t2.join();
  t3.join();

  SYNC_REQUIRE(!consistency_violation.load());
  SYNC_REQUIRE(r1_successes.load() > 0);
  SYNC_REQUIRE(r2_successes.load() > 0);
  SYNC_REQUIRE(r3_successes.load() > 0);
}

// A second sink must fail to take the same shared-frame ring instead of
// truncating, re-initializing, or scrubbing the first writer's mapping.
SYNC_TEST(linux_camera_sink_second_writer_cannot_scrub_the_first_writer) {
  const auto shm_file = test_temp_path();
  DeviceOps operations;
  camera::LinuxCameraSink first({
      .shm_path = shm_file,
      .enable_shm = true,
      .device_operations = &operations,
  });
  SYNC_REQUIRE(first.available());

  const int fd = ::open(shm_file.c_str(), O_RDONLY | O_NOFOLLOW);
  SYNC_REQUIRE(fd >= 0);
  std::uint32_t before = 0;
  SYNC_REQUIRE(::pread(fd, &before, sizeof(before), 0) == sizeof(before));
  {
    DeviceOps second_operations;
    camera::LinuxCameraSink second({
        .shm_path = shm_file,
        .enable_shm = true,
        .device_operations = &second_operations,
    });
  }
  std::uint32_t after = 0;
  const auto count = ::pread(fd, &after, sizeof(after), 0);
  ::close(fd);
  struct stat st{};
  SYNC_REQUIRE(::stat(shm_file.c_str(), &st) == 0);
  SYNC_REQUIRE(count == sizeof(after));
  SYNC_REQUIRE(before == camera::kFrameRingMagic);
  SYNC_REQUIRE(after == before);
}

// A file that replaced the ring pathname belongs to whoever created it: the
// sink must not unlink it on close.
SYNC_TEST(linux_camera_sink_preserves_a_replacement_file_on_close) {
  const auto shm_file = test_temp_path();
  const auto original_path = shm_file + ".original";
  const char canary[] = "CANARY_DATA_DO_NOT_OVERWRITE";
  DeviceOps operations;
  {
    camera::LinuxCameraSink sink({
        .shm_path = shm_file,
        .enable_shm = true,
        .device_operations = &operations,
    });
    SYNC_REQUIRE(sink.available());
    SYNC_REQUIRE(::rename(shm_file.c_str(), original_path.c_str()) == 0);
    const int fd = ::open(shm_file.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
    SYNC_REQUIRE(fd >= 0);
    SYNC_REQUIRE(::write(fd, canary, sizeof(canary)) == sizeof(canary));
    ::close(fd);
  }
  const int fd = ::open(shm_file.c_str(), O_RDONLY | O_NOFOLLOW);
  char actual[sizeof(canary)]{};
  const auto count = fd < 0 ? -1 : ::read(fd, actual, sizeof(actual));
  if (fd >= 0) ::close(fd);
  ::unlink(shm_file.c_str());
  ::unlink(original_path.c_str());
  SYNC_REQUIRE(count == sizeof(canary));
  SYNC_REQUIRE(std::memcmp(actual, canary, sizeof(canary)) == 0);
}

// The sink's shutdown scrub must run through the frame-ring reader
// protocol. A consumer in another process that is mid-read when the sink
// closes cannot be excluded by this process's writer lock, and a raw
// zeroing of the mapping leaves a zeroed -- and therefore even -- slot
// sequence behind, so the consumer's torn-frame check accepts it and a
// scrubbed frame validates as complete. Reproduce that deschedule
// deterministically: the consumer loads the publication count, the sink
// closes and scrubs the ring, then the consumer validates its slot.
SYNC_TEST(linux_camera_sink_close_scrub_cannot_validate_a_frame_for_a_paused_reader) {
  const auto shm_file = test_temp_path();
  DeviceOps operations;
  const std::size_t stride =
      static_cast<std::size_t>(camera::kCanvas.width) * 4U;

  std::optional<PosixShmReaderMapping> mapping;
  std::uint32_t paused_index = 0;
  {
    camera::LinuxCameraSink sink({
        .shm_path = shm_file,
        .enable_shm = true,
        .device_operations = &operations,
    });
    SYNC_REQUIRE(sink.available());

    mapping.emplace(shm_file);
    SYNC_REQUIRE(mapping->valid());
    camera::FrameRingReader reader(mapping->mapping());
    SYNC_REQUIRE(reader.valid());

    // A live consumer records demand, so submit() publishes into the ring.
    reader.record_demand(camera::camera_clock_us());
    SYNC_REQUIRE(sink.submit(sink_frame(frame(std::byte{0x5A}))) ==
                 camera::CameraSinkSubmit::Accepted);

    // The last complete frame is readable while the writer is live: the
    // teardown must not take that away from a consumer that finishes its
    // read before the scrub starts.
    std::vector<std::byte> out(stride * camera::kCanvas.height);
    std::uint64_t presentation = 0;
    SYNC_REQUIRE(reader.read(out, stride, presentation));
    SYNC_REQUIRE(out[0] == std::byte{0x5A});

    // The consumer is descheduled between the publication-count load and
    // its slot validation -- across the sink's whole shutdown scrub. These
    // are the opening steps of FrameRingReader::read(), verbatim.
    auto* header = reinterpret_cast<camera::FrameRingHeader*>(
        mapping->mapping().data());
    const std::uint64_t newest =
        header->newest.load(std::memory_order_acquire);
    SYNC_REQUIRE(newest != 0);
    paused_index = static_cast<std::uint32_t>(newest % camera::kFrameRingSlots);
  }  // the sink closes: the writer joins, the device closes, the ring scrubs

  auto* header = reinterpret_cast<camera::FrameRingHeader*>(
      mapping->mapping().data());
  const std::byte* payload = mapping->mapping().data() +
                             sizeof(camera::FrameRingHeader) +
                             static_cast<std::size_t>(paused_index) *
                                 camera::kFrameRingSlotBytes;

  // The consumer resumes: the remaining read() steps, verbatim. A scrubbed
  // slot must not validate as a complete frame.
  std::vector<std::byte> torn(camera::kFrameRingSlotBytes);
  const std::uint64_t before =
      header->slot[paused_index].sequence.load(std::memory_order_acquire);
  std::memcpy(torn.data(), payload, camera::kFrameRingSlotBytes);
  const std::uint64_t after =
      header->slot[paused_index].sequence.load(std::memory_order_acquire);
  const bool would_complete = ((before & 1U) == 0) && (before == after);
  SYNC_REQUIRE(!would_complete);

  // The retry the protocol prescribes fails as well: the ring is retired,
  // and a reader constructed on the scrubbed mapping rejects it outright.
  camera::FrameRingReader retired_reader(mapping->mapping());
  SYNC_REQUIRE(!retired_reader.valid());
  std::vector<std::byte> again(camera::kFrameRingSlotBytes);
  std::uint64_t discarded = 0;
  SYNC_REQUIRE(!retired_reader.read(again, stride, discarded));

  // The scrub still scrubs: the paused consumer's copy holds no retained
  // pixels, and the pathname is gone.
  bool all_zero = true;
  for (const std::byte byte : torn) {
    if (byte != std::byte{0}) {
      all_zero = false;
      break;
    }
  }
  SYNC_REQUIRE(all_zero);
  struct stat st{};
  SYNC_REQUIRE(::stat(shm_file.c_str(), &st) != 0);
}

// Live writes must follow one absolute 60 FPS slot grid. A deadline set 17 ms
// after each write's completion makes every period write_time + 17 ms, so a
// 5 ms device write paces at 22 ms (about 45 FPS) and drifts by the write
// duration per frame. On the absolute grid the same 5 ms write starts at the
// 16.67 ms slot boundaries: the schedule skips overdue slots after an
// overrun instead of shifting.
SYNC_TEST(linux_camera_sink_paces_live_writes_on_an_absolute_60fps_grid) {
  paced_clock_now_us.store(10'000'000, std::memory_order_relaxed);
  paced_clock_running.store(true, std::memory_order_relaxed);
  std::thread ticker([] {
    auto last = std::chrono::steady_clock::now();
    while (paced_clock_running.load(std::memory_order_relaxed)) {
      std::this_thread::sleep_for(std::chrono::microseconds(250));
      const auto now = std::chrono::steady_clock::now();
      const std::uint64_t real_us = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(now - last)
              .count());
      paced_clock_now_us.fetch_add(real_us / 10U, std::memory_order_relaxed);
      last = now;
    }
  });

  DeviceOps operations;
  operations.paced = true;
  operations.write_duration_ms = 5;  // each device write consumes 5 fake ms

  constexpr unsigned kExpectedWrites = 24;
  std::vector<std::uint64_t> starts;
  {
    camera::LinuxCameraSink sink({.device_operations = &operations,
                                  .clock_ms = paced_clock_ms});
    SYNC_REQUIRE(sink.available());
    SYNC_REQUIRE(sink.healthy());

    const auto bytes = frame(std::byte{0x21});
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (operations.copy_write_starts().size() < kExpectedWrites &&
           std::chrono::steady_clock::now() < deadline) {
      (void)sink.submit(sink_frame(bytes));
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    starts = operations.copy_write_starts();
  }
  paced_clock_running.store(false, std::memory_order_relaxed);
  ticker.join();

  SYNC_REQUIRE(starts.size() >= kExpectedWrites);
  const std::uint64_t span = starts.back() - starts.front();
  const double mean_period =
      static_cast<double>(span) / static_cast<double>(starts.size() - 1);
  // The completion-relative deadline produces write_duration + 17 ms = 22 ms
  // per frame here (about 45 FPS). The absolute 60 FPS grid produces the
  // 16.667 ms slot period. The mean period over the whole run is the
  // discriminator: a loaded host cannot push a 16.667 ms grid mean past
  // 19.0 ms (it would need sustained stalls, and the one-tenth fake-clock
  // rate plus the run length absorb the stalls a test host does produce),
  // while the completion-relative deadline sits at 22 ms and fails. A mean
  // below 14.5 ms would mean the grid is not pacing at all.
  SYNC_REQUIRE(mean_period <= 19.0);
  SYNC_REQUIRE(mean_period >= 14.5);
}

SYNC_TEST(linux_camera_sink_skips_a_slot_consumed_by_a_boundary_overrun) {
  paced_clock_now_us.store(10'000'000, std::memory_order_relaxed);
  paced_clock_running.store(true, std::memory_order_relaxed);
  std::thread ticker([] {
    auto last = std::chrono::steady_clock::now();
    while (paced_clock_running.load(std::memory_order_relaxed)) {
      std::this_thread::sleep_for(std::chrono::microseconds(250));
      const auto now = std::chrono::steady_clock::now();
      const std::uint64_t real_us = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(now - last)
              .count());
      paced_clock_now_us.fetch_add(real_us / 10U, std::memory_order_relaxed);
      last = now;
    }
  });

  DeviceOps operations;
  operations.paced = true;
  operations.write_duration_ms = 16;

  constexpr unsigned kExpectedWrites = 12;
  std::vector<std::uint64_t> starts;
  {
    camera::LinuxCameraSink sink({.device_operations = &operations,
                                  .clock_ms = paced_clock_ms});
    SYNC_REQUIRE(sink.available());
    SYNC_REQUIRE(sink.healthy());

    const auto bytes = frame(std::byte{0x43});
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (operations.copy_write_starts().size() < kExpectedWrites &&
           std::chrono::steady_clock::now() < deadline) {
      (void)sink.submit(sink_frame(bytes));
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    starts = operations.copy_write_starts();
  }
  paced_clock_running.store(false, std::memory_order_relaxed);
  ticker.join();

  SYNC_REQUIRE(starts.size() >= kExpectedWrites);
  std::uint64_t smallest_gap = std::numeric_limits<std::uint64_t>::max();
  for (std::size_t index = 1; index < starts.size(); ++index) {
    const std::uint64_t gap = starts[index] - starts[index - 1];
    if (gap < smallest_gap) smallest_gap = gap;
  }
  SYNC_REQUIRE(smallest_gap >= 17);
}
