#include "gtest/gtest.h"

#include "utl/progress_tracker.h"

int main(int argc, char** argv) {
  auto const progress_tracker = utl::activate_progress_tracker("test");

  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
