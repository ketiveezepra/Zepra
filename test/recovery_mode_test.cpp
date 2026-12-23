// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Recovery mode (NeolyxOS Rescue): the command line, the temporary profile
// (made fresh, used by every store, deleted at exit, never the real one) and
// the start page banner.
#include "recovery_mode.hpp"
#include "user_data.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
namespace RM = ZepraBrowser::Recovery;
namespace UD = ZepraBrowser::UserData;

namespace {

// Every file below a folder (names relative to it)
std::vector<std::string> filesUnder(const fs::path& dir) {
    std::vector<std::string> out;
    std::error_code ec;
    if (!fs::exists(dir, ec)) return out;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        out.push_back(fs::relative(it->path(), dir, ec).generic_string());
    }
    return out;
}

class RecoveryModeTest : public ::testing::Test {
protected:
    fs::path root, realProfile, tempBase;

    void SetUp() override {
        root = fs::temp_directory_path() / ("zepra-recovery-test-" + std::to_string(::getpid()) + "-" +
                                            ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(root);
        realProfile = root / "real-profile";
        tempBase = root / "tmp";
        fs::create_directories(tempBase);
        // The "real" profile, as a normal run would find it
        setenv("ZEPRA_PROFILE_DIR", realProfile.c_str(), 1);
    }

    void TearDown() override {
        RM::leave();
        unsetenv("ZEPRA_PROFILE_DIR");
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

}  // namespace

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

TEST(RecoveryCommandLine, FlagAnywhereAndOneStartArgument) {
    const char* none[] = {"zepra_browser"};
    RM::CommandLine plain = RM::parseCommandLine(1, none);
    EXPECT_FALSE(plain.recovery);
    EXPECT_TRUE(plain.startArg.empty());

    const char* before[] = {"zepra_browser", "--recovery", "https://example.com/"};
    RM::CommandLine a = RM::parseCommandLine(3, before);
    EXPECT_TRUE(a.recovery);
    EXPECT_EQ(a.startArg, "https://example.com/");
    EXPECT_TRUE(a.ignored.empty());

    const char* after[] = {"zepra_browser", "page.html", "--recovery", "extra"};
    RM::CommandLine b = RM::parseCommandLine(4, after);
    EXPECT_TRUE(b.recovery);
    EXPECT_EQ(b.startArg, "page.html");
    ASSERT_EQ(b.ignored.size(), 1u);
    EXPECT_EQ(b.ignored[0], "extra");
}

TEST(RecoveryCommandLine, DoubleDashEndsOptions) {
    const char* args[] = {"zepra_browser", "--unknown", "--", "--recovery"};
    RM::CommandLine c = RM::parseCommandLine(4, args);
    EXPECT_FALSE(c.recovery);
    EXPECT_EQ(c.startArg, "--recovery");   // a file named so
    ASSERT_EQ(c.ignored.size(), 1u);
    EXPECT_EQ(c.ignored[0], "--unknown");
}

TEST(RecoveryCommandLine, AccountOptionIsKnown) {
    const char* args[] = {"zepra_browser", "--account=0123456789abcdef", "--recovery"};
    RM::CommandLine c = RM::parseCommandLine(3, args);
    EXPECT_TRUE(c.recovery);
    EXPECT_TRUE(c.startArg.empty());
    EXPECT_TRUE(c.ignored.empty());
}

TEST(RecoveryCommandLine, NullArgumentsAreSkipped) {
    const char* args[] = {"zepra_browser", nullptr, "--recovery"};
    EXPECT_TRUE(RM::parseCommandLine(3, args).recovery);
    EXPECT_FALSE(RM::parseCommandLine(2, nullptr).recovery);
}

// ---------------------------------------------------------------------------
// The temporary profile
// ---------------------------------------------------------------------------

TEST_F(RecoveryModeTest, NormalRunUsesTheRealProfile) {
    EXPECT_FALSE(RM::active());
    EXPECT_EQ(UD::profileDir(), realProfile.string());
    EXPECT_STREQ(RM::windowTitle(), RM::kNormalWindowTitle);
    EXPECT_TRUE(RM::sessionRestoreAllowed());
    EXPECT_TRUE(RM::extensionsAllowed());
    EXPECT_TRUE(RM::passwordSavingAllowed());
}

TEST_F(RecoveryModeTest, ResolverReturnsAFreshTemporaryFolder) {
    std::string error;
    ASSERT_TRUE(RM::enter(tempBase.string(), &error)) << error;
    ASSERT_TRUE(RM::active());

    const fs::path profile = UD::profileDir();
    EXPECT_EQ(profile.string(), RM::profilePath());
    EXPECT_EQ(UD::temporaryProfile(), RM::profilePath());
    EXPECT_EQ(profile.parent_path(), tempBase);
    EXPECT_EQ(profile.filename().string().rfind(RM::kFolderPrefix, 0), 0u);
    EXPECT_NE(profile, realProfile);
    EXPECT_TRUE(fs::is_directory(profile));
    // Only the owner file: nothing from an earlier run
    EXPECT_EQ(filesUnder(profile), std::vector<std::string>{RM::kOwnerFile});
#ifndef _WIN32
    struct stat info {};
    ASSERT_EQ(stat(profile.c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777, 0700u);
#endif
    // The environment's profile does not win over the temporary one
    EXPECT_EQ(UD::profileDir(), profile.string());
    EXPECT_EQ(UD::defaultDownloadDir(), (profile / "Downloads").string());
    EXPECT_EQ(UD::Settings{}.effectiveDownloadDir(), (profile / "Downloads").string());

    EXPECT_STREQ(RM::windowTitle(), "Zepra \xE2\x80\x94 NeolyxOS Rescue");
    EXPECT_FALSE(RM::sessionRestoreAllowed());
    EXPECT_FALSE(RM::extensionsAllowed());
    EXPECT_FALSE(RM::updatesAllowed());
    EXPECT_FALSE(RM::passwordSavingAllowed());
    EXPECT_FALSE(RM::userStartPageAllowed());

    // A second enter() keeps the same folder
    EXPECT_TRUE(RM::enter(tempBase.string()));
    EXPECT_EQ(RM::profilePath(), profile.string());
}

TEST_F(RecoveryModeTest, WritesStayOutOfTheRealProfile) {
    ASSERT_TRUE(RM::enter(tempBase.string()));
    const std::string dir = UD::profileDir();

    // What the browser writes during a run, through the same paths it uses
    UD::Settings settings;
    settings.searchEngine = "duckduckgo";
    ASSERT_TRUE(settings.save(dir + "/settings.ini"));
    UD::BookmarkStore bookmarks(dir + "/bookmarks.tsv");
    bookmarks.add("https://example.com/", "Example");
    ASSERT_TRUE(bookmarks.save());
    UD::HistoryStore history(dir + "/history.tsv");
    history.recordVisit("https://example.com/guide", "Guide");
    ASSERT_TRUE(history.save());
    UD::Session session;
    session.tabs.push_back(UD::SessionTab{});
    session.tabs.back().url = "https://example.com/";
    ASSERT_TRUE(session.save(dir + "/session.tsv"));
    ASSERT_TRUE(UD::writeFileAtomic(dir + "/cookies.txt", "# Zepra cookies v2\n"));
    fs::create_directories(fs::path(dir) / "localStorage");
    std::ofstream(fs::path(dir) / "localStorage" / "https_example.com_443") << "k=v\n";

    EXPECT_FALSE(fs::exists(realProfile)) << "the real profile was created or written";
    EXPECT_GE(filesUnder(dir).size(), 6u);

    // Read back in the same run
    EXPECT_EQ(UD::Settings::load(dir + "/settings.ini").searchEngine, "duckduckgo");

    RM::leave();
    EXPECT_FALSE(RM::active());
    EXPECT_FALSE(fs::exists(dir)) << "the temporary profile was not deleted";
    EXPECT_TRUE(filesUnder(tempBase).empty());
    // Back to the normal profile, which still has none of it
    EXPECT_EQ(UD::profileDir(), realProfile.string());
    EXPECT_TRUE(filesUnder(realProfile).empty());
    RM::leave();   // twice is harmless
}

TEST_F(RecoveryModeTest, TemporaryProfileWinsOverAnAccountFolder) {
    ASSERT_TRUE(RM::enter(tempBase.string()));
    const std::string temporary = UD::profileDir();
    UD::setProfileDir((realProfile / "accounts" / "0123456789abcdef").string());
    EXPECT_EQ(UD::profileDir(), temporary);
    UD::setProfileDir("");
    RM::leave();
}

TEST_F(RecoveryModeTest, EachRunGetsItsOwnFolder) {
    ASSERT_TRUE(RM::enter(tempBase.string()));
    const std::string first = RM::profilePath();
    std::ofstream(fs::path(first) / "history.tsv") << "x\n";
    RM::leave();
    ASSERT_TRUE(RM::enter(tempBase.string()));
    EXPECT_NE(RM::profilePath(), first);
    EXPECT_FALSE(fs::exists(fs::path(RM::profilePath()) / "history.tsv"));
}

TEST_F(RecoveryModeTest, RefusesAMissingOrRelativeBase) {
    std::string error;
    EXPECT_FALSE(RM::enter((root / "missing").string(), &error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(RM::enter("relative/dir", &error));
    EXPECT_FALSE(RM::enter("", &error));
    EXPECT_FALSE(RM::active());
    EXPECT_EQ(UD::profileDir(), realProfile.string());
}

#ifndef _WIN32
TEST_F(RecoveryModeTest, StaleFoldersOfDeadRunsAreRemoved) {
    // A crashed run: its folder names a process that is gone
    const fs::path crashed = tempBase / (std::string(RM::kFolderPrefix) + "dead01");
    fs::create_directories(crashed / "cache");
    std::ofstream(crashed / RM::kOwnerFile) << 2147483646 << '\n';   // above any pid_max
    std::ofstream(crashed / "cookies.txt") << "secret\n";
    // A running one (this process) and an unrelated folder stay
    const fs::path live = tempBase / (std::string(RM::kFolderPrefix) + "live01");
    fs::create_directories(live);
    std::ofstream(live / RM::kOwnerFile) << ::getpid() << '\n';
    const fs::path other = tempBase / "something-else";
    fs::create_directories(other);
    std::ofstream(other / RM::kOwnerFile) << 2147483646 << '\n';
    // A link with our prefix is never followed
    const fs::path target = root / "keep-me";
    fs::create_directories(target);
    std::ofstream(target / RM::kOwnerFile) << 2147483646 << '\n';
    fs::create_directory_symlink(target, tempBase / (std::string(RM::kFolderPrefix) + "link01"));

    ASSERT_TRUE(RM::enter(tempBase.string()));
    EXPECT_FALSE(fs::exists(crashed));
    EXPECT_TRUE(fs::exists(live));
    EXPECT_TRUE(fs::exists(other));
    EXPECT_TRUE(fs::exists(target / RM::kOwnerFile));
    EXPECT_EQ(RM::removeStaleProfiles(tempBase.string()), 0u);
}

TEST_F(RecoveryModeTest, TemporaryBaseIsAbsolute) {
    setenv("TMPDIR", tempBase.c_str(), 1);
    EXPECT_EQ(RM::temporaryBase(), tempBase.string());
    setenv("TMPDIR", "relative", 1);
    EXPECT_EQ(RM::temporaryBase(), "/tmp");
    unsetenv("TMPDIR");
    EXPECT_EQ(RM::temporaryBase(), "/tmp");
}
#endif

// ---------------------------------------------------------------------------
// The start page banner
// ---------------------------------------------------------------------------

TEST(RecoveryBanner, NamesRescueAndEveryHelpLink) {
    const std::string banner = RM::bannerHtml();
    EXPECT_NE(banner.find("NeolyxOS Rescue"), std::string::npos);
    ASSERT_GT(std::size(RM::kHelpLinks), 0u);
    for (const RM::HelpLink& link : RM::kHelpLinks) {
        EXPECT_EQ(std::string(link.url).rfind("https://", 0), 0u) << link.url;
        EXPECT_NE(banner.find(std::string("href=\"") + link.url + "\""), std::string::npos) << link.url;
        EXPECT_NE(banner.find(link.title), std::string::npos) << link.title;
    }
    EXPECT_EQ(banner.find("<script"), std::string::npos);
}

TEST(RecoveryBanner, GoesAtTheTopOfBody) {
    const std::string page = "<html><head><title>New Tab</title></head><BODY class=\"x\"><div>tiles</div></body></html>";
    const std::string out = RM::injectBanner(page);
    const size_t body = out.find("<BODY class=\"x\">");
    ASSERT_NE(body, std::string::npos);
    EXPECT_EQ(out.find("<div class=\"rescue-banner\""), body + std::string("<BODY class=\"x\">").size());
    EXPECT_LT(out.find("rescue-banner"), out.find("tiles"));
    EXPECT_EQ(RM::injectBanner("<p>no body</p>"), "<p>no body</p>");
}
