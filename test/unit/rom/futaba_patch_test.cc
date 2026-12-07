#include "rom/futaba_patch.h"

#include <gtest/gtest.h>

namespace yaze::rom {
namespace {

TEST(FutabaPatchTest, DiffJoinsSmallGapsButNotAcrossKeepOut) {
  std::vector<uint8_t> base(64, 0), edited(64, 0);
  edited[10] = 1;
  edited[12] = 2;  // gap of 1: joined
  edited[30] = 3;
  edited[34] = 4;  // gap of 3: joined
  edited[50] = 5;
  edited[52] = 6;  // gap of 1, but byte 51 is kept out
  auto runs = DiffToRuns(base, edited, {{51, 52}}, 3);
  ASSERT_TRUE(runs.ok());
  ASSERT_EQ(runs->size(), 4u);
  EXPECT_EQ((*runs)[0].pc, 10u);
  EXPECT_EQ((*runs)[0].bytes, (std::vector<uint8_t>{1, 0, 2}));
  EXPECT_EQ((*runs)[1].pc, 30u);
  EXPECT_EQ((*runs)[1].bytes.size(), 5u);
  EXPECT_EQ((*runs)[2].pc, 50u);
  EXPECT_EQ((*runs)[3].pc, 52u);

  EXPECT_FALSE(DiffToRuns(base, std::vector<uint8_t>(63), {}, 3).ok());
}

TEST(FutabaPatchTest, ConflictsAreClipped) {
  std::vector<PatchRun> runs = {{100, std::vector<uint8_t>(10, 1)}};
  auto c = FindConflicts(runs, {{95, 102}, {108, 200}, {300, 400}});
  ASSERT_EQ(c.size(), 2u);
  EXPECT_EQ(c[0].pc_begin, 100u);
  EXPECT_EQ(c[0].pc_end, 102u);
  EXPECT_EQ(c[1].pc_begin, 108u);
  EXPECT_EQ(c[1].pc_end, 110u);
}

TEST(FutabaPatchTest, WritesOrgAndDbAndSplitsBanks) {
  EXPECT_EQ(LoRomAddress(0x0D1F15, true), 0x9A9F15u);
  EXPECT_EQ(LoRomAddress(0x0D1F15, false), 0x1A9F15u);
  std::vector<PatchRun> runs = {{0x7FFE, {1, 2, 3, 4}}};
  FutabaPatchOptions options;
  options.header = {"test"};
  const std::string text = WriteFutabaPatch(runs, options);
  EXPECT_NE(text.find("; test"), std::string::npos);
  EXPECT_NE(text.find("pushpc"), std::string::npos);
  EXPECT_NE(text.find("org $80FFFE"), std::string::npos);
  EXPECT_NE(text.find("\tdb $01,$02\n"), std::string::npos);
  EXPECT_NE(text.find("org $818000"), std::string::npos);
  EXPECT_NE(text.find("\tdb $03,$04\n"), std::string::npos);
  EXPECT_NE(text.find("pullpc"), std::string::npos);
}

}  // namespace
}  // namespace yaze::rom
