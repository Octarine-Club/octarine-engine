// Unit tests for octarine::InstanceLock:
//   1. Same-directory contention returns false while another InstanceLock holds the lock.
//   2. Distinct directories can be locked concurrently.
//   3. RAII destruction releases the lock and allows immediate re-acquisition.
//   4. Move construction/assignment transfers ownership cleanly without dropping the lock.

#include <filesystem>
#include <string>
#include <utility>

#include "General/InstanceLock.h"
#include "TestHarness.h"

using octarine::InstanceLock;
using octarine::test::Check;
namespace fs = std::filesystem;

OCTARINE_TEST_SUITE(InstanceLockTest) {
  const fs::path rootDir = fs::temp_directory_path() / "octarine-instance-lock-test";
  const fs::path dirA = rootDir / "save_a";
  const fs::path dirB = rootDir / "save_b";
  std::error_code ec;
  fs::remove_all(rootDir, ec);

  // Empty path must fail cleanly.
  {
    InstanceLock emptyLock;
    Check(!emptyLock.TryAcquire(""), "TryAcquire rejects empty saveDataPath");
    Check(!emptyLock.IsAcquired(), "IsAcquired remains false after empty path failure");
  }

  // Same-dir contention + distinct-dir parallel acquisition + RAII release.
  {
    InstanceLock lockA;
    Check(lockA.TryAcquire(dirA.string()), "first TryAcquire on dirA succeeds");
    Check(lockA.IsAcquired(), "lockA reports IsAcquired() == true");
    Check(fs::exists(dirA / ".instance.lock"), ".instance.lock file created in dirA");

    InstanceLock lockAContend;
    Check(!lockAContend.TryAcquire(dirA.string()), "second TryAcquire on same dirA returns false");
    Check(!lockAContend.IsAcquired(), "contending lock reports IsAcquired() == false");
    Check(lockAContend.LastAcquireResult() == InstanceLock::AcquireResult::AlreadyRunning,
          "contending lock reports AcquireResult::AlreadyRunning");

    InstanceLock lockB;
    Check(lockB.TryAcquire(dirB.string()), "TryAcquire on distinct dirB succeeds in parallel");
    Check(lockB.IsAcquired() && lockA.IsAcquired(), "distinct-dir locks coexist");
  }

  // After lockA leaves scope, RAII Release() allows re-acquiring dirA.
  {
    InstanceLock lockReacquire;
    Check(lockReacquire.TryAcquire(dirA.string()), "re-acquire succeeds after previous RAII release");
    Check(lockReacquire.IsAcquired(), "re-acquired lock reports IsAcquired() == true");

    // Move ownership transfers the lock without releasing it.
    InstanceLock lockMoved(std::move(lockReacquire));
    // NOLINTNEXTLINE(bugprone-use-after-move) - intentionally verifying moved-from invariant
    Check(!lockReacquire.IsAcquired(), "moved-from InstanceLock reports IsAcquired() == false");
    Check(lockMoved.IsAcquired(), "moved-to InstanceLock reports IsAcquired() == true");

    InstanceLock contendAfterMove;
    Check(!contendAfterMove.TryAcquire(dirA.string()), "contention still fails while moved-to lock is held");

    lockMoved.Release();
    Check(!lockMoved.IsAcquired(), "explicit Release() clears IsAcquired()");

    InstanceLock afterRelease;
    Check(afterRelease.TryAcquire(dirA.string()), "TryAcquire succeeds after explicit Release()");
  }

  fs::remove_all(rootDir, ec);
  return octarine::test::Result();
}
