// SPDX-License-Identifier: GPL-3.0-or-later

// Reuse the host test's IPC/VM stubs, then exercise the real lookup's lifetime
// contract while another thread removes its last mapping and collects entries.
#include <sys/wait.h>
#include <thread>
#define main existing_memobjtest_main
#include "memobjtest.cpp"
#undef main
#ifndef MEMOBJ_SNAPSHOT_SOURCE
#define MEMOBJ_SNAPSHOT_SOURCE "../../kernel/memobj.cpp"
#endif
#include MEMOBJ_SNAPSHOT_SOURCE

int main() {
  const char* base = getenv("TMPDIR");
  if (!base || !*base) base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[256];
  snprintf(root, sizeof root, "%s/memobj-pin.XXXXXX", base);
  if (!mkdtemp(root)) fatal("make snapshot pin directory");
  snprintf(path::g_shm_dir, sizeof path::g_shm_dir, "%s/.ikernel-shm", root);
  shm::init();
  memobj::init(/*mapping_locks=*/true);
  constexpr uint64_t src = 0x402000000ull, dst = 0x402100000ull, len = 128 * 1024;
  for (bool split : {false, true}) {
    if (mmap(reinterpret_cast<void*>(src), len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
      fatal("map snapshot pin source");
    memset(reinterpret_cast<void*>(src), 0x69, len);
    uint64_t size = len, root_id = 0;
    uint32_t port = 0;
    if (memobj::make_entry(&size, src, PROT_READ | 0x200000u, 0, &port) ||
        entry_of(port, &root_id) != mig::Kobj::kMemEntry)
      fatal("create snapshot pin source");
    ipc::port_deallocate(port);
    if (split) memobj::on_protect(src + len / 2, len / 2, PROT_READ);
    int replacement = 0;
    {
      memobj::SnapshotBacking snap{};
      if (!memobj::find_local_snapshot(src, len, &snap)) fatal("find snapshot before unmap");
      // Force the entire old lookup-to-retain window, with no scheduler timing guess.
      pthread_t worker;
      if (pthread_create(&worker, nullptr, +[](void* arg) -> void* {
            vm::release(src, len);
            memobj::collect_unlocked();
            int fd = memobj::new_backing(len, static_cast<int*>(arg), true);
            const uint8_t byte = 0xa7;
            if (fd < 0 || pwrite(fd, &byte, 1, 0) != 1) fatal("create replacement snapshot");
            close(fd);
            return nullptr;
          }, &replacement)) fatal("start snapshot unmapper");
      pthread_join(worker, nullptr);

      bool immutable = false;
      const bool retained = memobj::retain(snap.entry_id, &immutable);
      int fd = retained ? memobj::fd_for(snap.entry_id, true) : -1;
      uint8_t byte = 0;
      const bool original = fd >= 0 && pread(fd, &byte, 1, snap.file_off) == 1 && byte == 0x69;
      if (fd >= 0) close(fd);
      char label[128];
      snprintf(label, sizeof label, "%s lookup pins original bytes across unmap and collection",
               split ? "split" : "single");
      check(retained && immutable && original && replacement != static_cast<int>(root_id), label);

      int view = memobj::new_view(snap.entry_id, snap.file_off, len, 1);
      uint64_t mapped = dst;
      const bool mapped_ok = view > 0 && !memobj::map_entry(view, &mapped, len, 0, 0, 0, true, PROT_READ);
      snprintf(label, sizeof label, "%s lookup transfers the original snapshot to a view",
               split ? "split" : "single");
      check(mapped_ok && *reinterpret_cast<const uint8_t*>(dst) == 0x69, label);
      vm::release(dst, len);
      if (view > 0) memobj::port_gone(view);
      if (retained) memobj::port_gone(snap.entry_id);
    }
    memobj::collect_unlocked();
    bool released = false;
    {
      shm::Hold guard(memobj::g->lock);
      released = !memobj::g->entries[root_id].used;
    }
    check(released, split ? "split lookup releases its pin at scope exit"
                          : "single lookup releases its pin at scope exit");
    memobj::port_gone(replacement);
    memobj::collect_unlocked();
  }
  // A resized buffer can consist of one protected snapshot and a new
  // anonymous tail. Readers of the same version should share one snapshot.
  enum class Tail { kPrivate, kFrozen, kShared, kMixed };
  for (Tail kind : {Tail::kPrivate, Tail::kFrozen, Tail::kShared, Tail::kMixed}) {
    const bool shared_tail = kind == Tail::kShared;
    const bool frozen = kind == Tail::kFrozen;
    constexpr uint64_t prefix = len - vm::kPage;
    constexpr uint64_t buffer = src + 2 * len;
    constexpr int readers = 6;
    auto alloc = [&](uint64_t at, size_t n, bool shared = false) {
      if (mmap(reinterpret_cast<void*>(at), n, PROT_READ | PROT_WRITE, MAP_ANONYMOUS |
               MAP_FIXED | (shared ? MAP_SHARED : MAP_PRIVATE), -1, 0) == MAP_FAILED)
        fatal("allocate extended snapshot");
      memobj::bump_maps_gen();
    };
    alloc(src, len);
    alloc(buffer, len);
    for (int i = 0; i < readers; ++i) alloc(dst + i * len, len);
    memset(reinterpret_cast<void*>(src), 0x2a, prefix);
    if (memobj::vm_copy(src, prefix, buffer)) fatal("make snapshot prefix");
    if (shared_tail) alloc(buffer + prefix, vm::kPage, true);
    memset(reinterpret_cast<void*>(buffer + prefix), 0x6e, vm::kPage);
    auto protect = [&](uint64_t n, int prot) {
      memobj::on_protect(buffer, n, prot);
      if (mprotect(reinterpret_cast<void*>(buffer), n, prot)) fatal("change snapshot access");
    };
    if (frozen || kind == Tail::kMixed) {
      // Real clients edit the first private page, freeze the store for
      // readers, then restore write access before building another version.
      memobj::prepare_write(buffer, prefix);
      *reinterpret_cast<uint8_t*>(buffer) = 0x2b;
      protect(frozen ? len : prefix, PROT_READ);
    }
    std::atomic<int> ready{0};
    std::atomic<bool> ok{true};
    std::thread workers[readers];
    for (int i = 0; i < readers; ++i) workers[i] = std::thread([&, i] {
      ++ready;
      while (ready.load() < readers) std::this_thread::yield();
      if (memobj::vm_copy(buffer, len, dst + i * len)) ok.store(false);
    });
    for (auto& worker : workers) worker.join();
    check(ok.load(), "concurrent copies of extended snapshot succeed");
    {
      memobj::SnapshotBacking pin;
      bool joined = memobj::find_local_snapshot(buffer, len, &pin);
      check(joined == (kind == Tail::kPrivate || frozen),
            "only a private extension with matching access can join a snapshot");
      bool all = true;
      if (joined) {
        for (int i = 0; i < readers; ++i)
          all &= maps_snapshot(dst + i * len, pin.entry_id, 0);
        check(all, "concurrent readers share the extended snapshot");
      }
    }
    if (frozen || kind == Tail::kMixed) {
      memobj::Region r{};
      check(memobj::region(buffer, &r) && r.prot == PROT_READ, "read-only prefix stays read-only");
      protect(frozen ? len : prefix, PROT_READ | PROT_WRITE);
    }
    memobj::prepare_write(buffer, len);
    memset(reinterpret_cast<void*>(buffer), 0xc3, len);
    bool intact = true;
    for (int i = 0; i < readers; ++i) {
      auto* p = reinterpret_cast<const uint8_t*>(dst + i * len);
      intact &= p[0] == ((frozen || kind == Tail::kMixed) ? 0x2b : 0x2a) &&
                p[prefix - 1] == 0x2a && p[prefix] == 0x6e && p[len - 1] == 0x6e;
      vm::release(dst + i * len, len);
    }
    check(intact && *reinterpret_cast<const uint8_t*>(src) == 0x2a,
          "rewriting prefix and tail leaves all copies intact");
    vm::release(buffer, len);
    vm::release(src, len);
    memobj::collect_unlocked();
  }
  {
    // A user file can have the same directory and leaf name as an entry.
    // Its map must not be silently replaced by a private ikernel snapshot.
    constexpr uint64_t prefix = len - vm::kPage;
    char dir[512], name[544];
    snprintf(dir, sizeof dir, "%s/.ikernel-shm/.ikernel-shm", root);
    snprintf(name, sizeof name, "%s/mem-1", dir);
    if (mkdir(dir, 0700)) fatal("create lookalike directory");
    int fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, prefix) ||
        mmap(reinterpret_cast<void*>(src), prefix, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0) == MAP_FAILED ||
        mmap(reinterpret_cast<void*>(src + prefix), vm::kPage, PROT_READ,
             MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED ||
        mmap(reinterpret_cast<void*>(dst), len, PROT_READ | PROT_WRITE,
             MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
      fatal("map lookalike prefix");
    close(fd);
    memobj::bump_maps_gen();
    memobj::MapInfo before{}, after{};
    check(memobj::map_info(src, &before) && before.hi == src + prefix &&
          !memobj::vm_copy(src, len, dst) && memobj::map_info(src, &after) &&
          before.hi == after.hi && !strcmp(before.path, after.path),
          "a similarly named file keeps its original backing");
    vm::release(src, len);
    vm::release(dst, len);
    memobj::collect_unlocked();
    if (unlink(name) || rmdir(dir)) fatal("remove lookalike prefix");
  }
  // The child's inherited private mapping survives the original descriptor,
  // port, and parent mapping. The fixture's host_pids only knows the parent,
  // so a maps scan alone would release this file too early.
  {
    uint64_t id = 0, mapped = dst;
    const uint32_t port = make_4page_entry(0x46, &id);
    if (memobj::map_entry(id, &mapped, 4 * vm::kPage, 0, 0, 0, true, PROT_READ))
      fatal("map for inherited lock");
    ipc::port_deallocate(port);
    int wait_for_parent[2];
    if (pipe(wait_for_parent)) fatal("make child gate");
    const pid_t child = fork();
    if (child < 0) fatal("fork snapshot reader");
    if (!child) {
      close(wait_for_parent[1]);
      char ch;
      const bool ok = read(wait_for_parent[0], &ch, 1) == 1 &&
                      *reinterpret_cast<const uint8_t*>(mapped) == 0x46;
      _exit(ok ? 0 : 1);
    }
    close(wait_for_parent[0]);
    vm::release(mapped, 4 * vm::kPage);
    memobj::collect_unlocked();
    check(memobj::g->mapping_locks.load() && memobj::g->entries[id].used,
          "snapshot held by inherited mapping after parent unmaps");
    if (write(wait_for_parent[1], "x", 1) != 1) fatal("wake snapshot reader");
    close(wait_for_parent[1]);
    int status = -1;
    check(waitpid(child, &status, 0) == child && status == 0, "child reads original snapshot");
    memobj::collect_unlocked();
    check(!memobj::g->entries[id].used, "snapshot reclaimable after last reader exits");
  }
  {
    // The default shm path contains a parent component, but /proc/maps
    // reports its canonical spelling when remap reopens the backing.
    snprintf(path::g_shm_dir, sizeof path::g_shm_dir, "%s/.ikernel-shm/../.ikernel-shm", root);
    uint64_t id = 0, mapped = dst, alias = dst + len;
    const uint32_t port = make_4page_entry(0x48, &id);
    int cur = 0, max = 0;
    const uint64_t bytes = 4 * vm::kPage;
    if (memobj::map_entry(id, &mapped, bytes, 0, 0, 0, true, PROT_READ) ||
        memobj::remap(&alias, bytes, 0, 0, mapped, true, &cur, &max))
      fatal("map and remap a private snapshot");
    ipc::port_deallocate(port);
    vm::release(mapped, bytes);
    memobj::collect_unlocked();
    check(memobj::g->entries[id].used && maps_snapshot(alias, id, 0),
          "reopened snapshot keeps the last remap alive");
    vm::release(alias, bytes);
    memobj::collect_unlocked();
    check(!memobj::g->entries[id].used, "snapshot reclaimed when remap disappears");
    snprintf(path::g_shm_dir, sizeof path::g_shm_dir, "%s/.ikernel-shm", root);
  }
  {
    // Contend with an exclusive probe during a mapping. The caller can
    // continue, but all tasks must subsequently use maps to collect.
    uint64_t id = 0, mapped = dst;
    const uint32_t port = make_4page_entry(0x59, &id);
    char file[path::kMax + 64];
    memobj::file_of(id, file, sizeof file);
    int block = open(file, O_RDWR | O_CLOEXEC);
    if (block < 0 || flock(block, LOCK_EX | LOCK_NB)) fatal("block lock acquisition");
    if (memobj::map_entry(id, &mapped, 4 * vm::kPage, 0, 0, 0, true, PROT_READ))
      fatal("map without lock");
    close(block);
    ipc::port_deallocate(port);
    memobj::collect_unlocked();
    check(!memobj::g->mapping_locks.load() && memobj::g->entries[id].used &&
          maps_snapshot(mapped, id, 0), "failed lock restores full process scan");
    vm::release(mapped, 4 * vm::kPage);
    memobj::collect_unlocked();
    check(!memobj::g->entries[id].used, "scan releases unlocked snapshot after unmap");
  }
  cleanup_dir(path::g_shm_dir);
  if (rmdir(root)) fatal("remove snapshot pin directory");
  printf("memobjsnapshotpintest: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
