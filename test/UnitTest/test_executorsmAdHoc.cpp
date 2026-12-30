#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <boost/program_options.hpp>
#include <boost/property_tree/ptree.hpp>

#include "rdb/faccbindev.hpp"
#include "rdbResult.hpp"
#include "retractor/lib/appConfig.hpp"
#include "retractor/lib/bus.hpp"
#include "retractor/lib/compiler.hpp"
#include "retractor/lib/CRSMath.hpp"
#include "retractor/lib/dataModel.hpp"
#include "retractor/lib/executorsmState.hpp"
#include "retractor/lib/lockManager.hpp"
#include "retractor/lib/qTree.hpp"
#include "retractor/lib/RQLParser.hpp"

// Wszystko, co dolacza executorsm.hpp, jest wyzej - pod makrem przechodzi wylacznie cialo klasy.
#define private public
#include "retractor/lib/executorsm.hpp"
#undef private

// Regula dolaczana ad-hoc bez zegara i IPC: attachAdHocRule wolane wprost miedzy zapisami
// strumienia, wiec granica historii jest znana co do rekordu. Strumien MEMORY ma pierscien
// o rozmiarze H+1 - najmniejszym, ktory obsluzy zakres siegajacy H rekordow wstecz.
class ExecutorsmAdHocRuleTest : public ::testing::TestWithParam<size_t> {
 protected:
  std::filesystem::path sandBoxFolder = std::filesystem::temp_directory_path() / "test_executorsmAdHoc_files";
  qTree plan;
  std::unique_ptr<dataModel> model;

  void SetUp() override {
    if (std::filesystem::is_directory(sandBoxFolder)) std::filesystem::remove_all(sandBoxFolder);
    std::filesystem::create_directories(sandBoxFolder);
    const auto inputFile = sandBoxFolder / "input.bin";
    std::ofstream(inputFile, std::ios::binary).write("\0\0\0\0", 4);
    const auto [status, keyword, streamName] = parserRQLString(
        plan, "STORAGE '" + sandBoxFolder.string() + "'\nDECLARE value INTEGER STREAM src, 1 BINFILE '" + inputFile.string() +
                  "'\nSELECT src[0] STREAM result FROM src RETENTION " + std::to_string(GetParam() + 1) + " STORAGE MEMORY\n");
    ASSERT_EQ(status, "OK");
    compiler compilePlan(plan);
    ASSERT_EQ(compilePlan.compile(), "OK");
    model                       = rdbtest::ok(dataModel::create(plan));
    pProc                       = model.get();
    executorsm::coreInstancePtr = &plan;
  }

  void TearDown() override {
    executorsm::coreInstancePtr = nullptr;
    pProc                       = nullptr;
    model.reset();
    if (std::filesystem::is_directory(sandBoxFolder)) std::filesystem::remove_all(sandBoxFolder);
  }
};

TEST_P(ExecutorsmAdHocRuleTest, attached_rule_first_dump_contains_only_records_after_attachment) {
  auto &runtime = *model->qSet.at("result");
  auto &output  = *runtime.outputPayload;
  for (int value = 10; value <= 12; ++value) {
    output.getPayload()->setItem(0, value);
    ASSERT_EQ(rdbtest::ok(output.write()), rdb::WriteStatus::Ok);
  }

  const auto historyDepth                  = static_cast<int>(GetParam());
  qTree copy                               = plan;
  const auto [status, keyword, streamName] = parserRQLString(
      copy, "RULE guard ON result WHEN result[0] > 0 DO DUMP " + std::to_string(-historyDepth) + " TO 1 RETENTION 4");
  ASSERT_EQ(status, "OK");
  ASSERT_EQ(executorsm::attachAdHocRule(copy, "result").get<std::string>("db"), "OK");

  const auto firstDump = sandBoxFolder / "result_guard_dump_0.tmp";
  for (int value = 13; value < 13 + historyDepth; ++value) {
    output.getPayload()->setItem(0, value);
    ASSERT_EQ(rdbtest::ok(output.write()), rdb::WriteStatus::Ok);
    ASSERT_RDB_OK(runtime.constructRulesAndUpdate(plan.getQuery("result")));
    EXPECT_FALSE(std::filesystem::exists(firstDump)) << "Regula wyzwolona przed zgromadzeniem wlasnej historii";
  }

  output.getPayload()->setItem(0, 13 + historyDepth);
  ASSERT_EQ(rdbtest::ok(output.write()), rdb::WriteStatus::Ok);
  ASSERT_RDB_OK(runtime.constructRulesAndUpdate(plan.getQuery("result")));
  std::ifstream dump(firstDump, std::ios::binary);
  ASSERT_TRUE(dump.is_open()) << "Regula nie wyzwolona przy pierwszym kompletnym oknie po dolaczeniu";
  for (int expectedValue = 13; expectedValue <= 13 + historyDepth; ++expectedValue) {
    std::int32_t actualValue = 0;
    dump.read(reinterpret_cast<char *>(&actualValue), sizeof(actualValue));
    ASSERT_EQ(dump.gcount(), sizeof(actualValue));
    EXPECT_EQ(actualValue, expectedValue);
  }
  EXPECT_EQ(dump.peek(), std::ifstream::traits_type::eof());
}

// #380: regula ad-hoc, ktorej plik zrzutu pokrywa sie z plikiem reguly dolaczonej wczesniej -
// tu Guard i guard na result, jeden plik na systemie nieczulym na wielkosc liter - dostaje odmowe
// parsera, a zywy plan zostaje bez niej.
TEST_P(ExecutorsmAdHocRuleTest, attached_rule_sharing_a_dump_file_is_refused) {
  // covers: executorsm.executorsm.13~1
  testing::internal::CaptureStderr();
  ASSERT_EQ(executorsm::getAdHoc("RULE Guard ON result WHEN result[0] > 0 DO DUMP 0 TO 1").get<std::string>("db"), "OK");
  const auto reply = executorsm::getAdHoc("RULE guard ON result WHEN result[0] > 1 DO DUMP 0 TO 1").get<std::string>("db");
  testing::internal::GetCapturedStderr();
  EXPECT_NE(reply.find("would write the same dump file"), std::string::npos) << reply;
  ASSERT_EQ(plan.getQuery("result").lRules.size(), 1U);
  EXPECT_EQ(plan.getQuery("result").lRules.front().name, "Guard");
}

TEST_P(ExecutorsmAdHocRuleTest, attached_rule_rejects_history_equal_to_memory_capacity) {
  const auto capacity                      = plan.getQuery("result").policy.second;
  qTree copy                               = plan;
  const auto [status, keyword, streamName] = parserRQLString(
      copy, "RULE guard ON result WHEN result[0] > 0 DO DUMP -" + std::to_string(capacity) + " TO 1 RETENTION 4");
  ASSERT_EQ(status, "OK");
  const auto reply = executorsm::attachAdHocRule(copy, "result").get<std::string>("db");
  EXPECT_TRUE(reply.starts_with("Rejected:")) << reply;
  EXPECT_NE(reply.find("needs " + std::to_string(capacity + 1)), std::string::npos) << reply;
  EXPECT_TRUE(plan.getQuery("result").lRules.empty());
}

// #746: zapytanie o jeden rekord glebsze niz pierscien `result`. Zywy plan zostaje bez `q` i z tym samym pierscieniem.
TEST_P(ExecutorsmAdHocRuleTest, attached_query_reading_past_the_memory_ring_is_refused) {
  // covers: executorsm.executorsm.26~1
  const auto capacity = plan.getQuery("result").policy.second;
  const auto nodes    = plan.size();
  testing::internal::CaptureStderr();
  const auto reply = executorsm::getAdHoc("SELECT * STREAM q FROM result>" + std::to_string(capacity)).get<std::string>("db");
  testing::internal::GetCapturedStderr();
  EXPECT_EQ(reply, "Rejected: stream 'result' keeps only " + std::to_string(capacity) +
                       " record(s) in memory, but the query needs " + std::to_string(capacity + 1));
  EXPECT_EQ(plan.size(), nodes);
  EXPECT_FALSE(plan.exists("q"));
  EXPECT_EQ(plan.getQuery("result").policy.second, capacity);
}

// #763: import pomija nazwe, ktora plan juz ma, wiec do 0.1.18 klient dostawal "OK", a strumien nie powstawal.
TEST_P(ExecutorsmAdHocRuleTest, attached_stream_with_a_name_in_use_is_refused) {
  // covers: executorsm.executorsm.27~1
  const auto nodes  = plan.size();
  const auto answer = [](const std::string &statement) {
    testing::internal::CaptureStderr();
    auto reply = executorsm::getAdHoc(statement).get<std::string>("db");
    testing::internal::GetCapturedStderr();
    return reply;
  };
  const auto refusal = [](const std::string &name) { return "Rejected: stream '" + name + "' already exists in this instance"; };
  EXPECT_EQ(answer("SELECT src[0]+1 STREAM result FROM src"), refusal("result"));
  EXPECT_EQ(answer("SELECT src[0] STREAM src FROM src"), refusal("src"));
  EXPECT_EQ(answer("DECLARE a INTEGER STREAM result, 1 TEXTFILE 'x.txt'"), refusal("result"));
  EXPECT_EQ(plan.size(), nodes);
}

INSTANTIATE_TEST_SUITE_P(BoundarySizes, ExecutorsmAdHocRuleTest, ::testing::Values(size_t{0}, size_t{1}, size_t{2}));
