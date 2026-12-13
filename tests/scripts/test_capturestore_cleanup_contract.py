import pathlib
import unittest


ROOT = pathlib.Path(__file__).parents[2]
LIVESTREAM_SINK_HEADER = ROOT / "src" / "logdata" / "include" / "livestreamfilesink.h"
LIVESTREAM_SINK_SOURCE = ROOT / "src" / "logdata" / "src" / "livestreamfilesink.cpp"


class CaptureStoreCleanupContractTest(unittest.TestCase):
    def test_async_cleanup_runs_off_thread_and_guards_active_paths(self):
        header = LIVESTREAM_SINK_HEADER.read_text()
        source = LIVESTREAM_SINK_SOURCE.read_text()

        self.assertIn("static void cleanupUnusedCapturesAsync(", header)
        self.assertIn("static void shutdownBackgroundWorkers();", header)
        method_start = source.index(
            "void LiveStreamFileSink::cleanupUnusedCapturesAsync("
        )
        method_end = source.index(
            "void LiveStreamFileSink::shutdownBackgroundWorkers()", method_start
        )
        method = source[method_start:method_end]

        self.assertIn("activeCapturePaths()", method)
        self.assertIn("cleanupWorkers().emplace_back(", method)
        self.assertIn("SecureCaptureDirectory", method)
        self.assertIn("removeRecursively()", method)

    def test_shutdown_joins_background_cleanup_workers(self):
        source = LIVESTREAM_SINK_SOURCE.read_text()
        method_start = source.index(
            "void LiveStreamFileSink::shutdownBackgroundWorkers()"
        )
        method_end = source.index("LiveStreamFileSink::LiveStreamFileSink(", method_start)
        method = source[method_start:method_end]

        self.assertIn("cleanupShuttingDown().store( true )", method)
        self.assertIn("worker.join();", method)


if __name__ == "__main__":
    unittest.main()
