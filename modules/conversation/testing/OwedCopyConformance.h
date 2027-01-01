#pragma once

// What a store of owed copies does (IOwedCopyStore): each one runs these cases, the in-memory one in conversation's
// tests and the app's in its storage tests. Include this in one test file of a binary and instantiate the suite:
//   INSTANTIATE_TEST_SUITE_P(Sqlite, OwedCopyConformance, ::testing::Values(OwedCopyKind{"Sqlite", make}),
//                            OwedCopyKindName);
#include "conversation/types/IOwedCopyStore.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <ostream>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

struct OwedCopyKind {
  std::string name;
  /** An empty store; what it needs beside itself goes with it. */
  std::function<std::shared_ptr<IOwedCopyStore>()> make;
};

inline std::string OwedCopyKindName(const ::testing::TestParamInfo<OwedCopyKind>& info) {
  return info.param.name;
}
inline void PrintTo(const OwedCopyKind& kind, std::ostream* os) {
  *os << kind.name;
}

class OwedCopyConformance : public ::testing::TestWithParam<OwedCopyKind> {
protected:
  void SetUp() override {
    store_ = GetParam().make();
    ASSERT_TRUE(store_);
  }
  static OwedCopy Row(const std::string& account, const std::string& device, const std::string& message,
                      const int64_t sent_at, const std::string& group = {}) {
    return {.account_id = account, .device = device, .group_id = group, .message_id = message, .sent_at = sent_at};
  }
  /** What `account`'s devices are owed, in the store's order: "device message". */
  std::vector<std::string> Of(const std::string& account) const {
    std::vector<std::string> out;
    const auto rows = store_->ListFor(account);
    EXPECT_TRUE(rows);
    for (const OwedCopy& row : rows.valueOr(std::vector<OwedCopy>{})) {
      EXPECT_EQ(row.account_id, account);
      out.push_back(row.device + " " + row.message_id);
    }
    return out;
  }
  static std::string Numbered(const std::string& name, const size_t n) {
    const std::string digits = std::to_string(n);
    return name + std::string(6 - digits.size(), '0') + digits;
  }
  std::shared_ptr<IOwedCopyStore> store_;
};

using Listed = std::vector<std::string>;

TEST_P(OwedCopyConformance, ARowComesBackAsItWasKeptOldestFirst) {
  ASSERT_TRUE(store_->Put(Row("account:bo", "laptop", "m2", 200, "group:g")));
  ASSERT_TRUE(store_->Put(Row("account:bo", "phone", "m1", 100)));
  ASSERT_TRUE(store_->Put(Row("account:cy", "phone", "m2", 200)));
  EXPECT_EQ(Of("account:bo"), (Listed{"phone m1", "laptop m2"}));
  const auto rows = store_->ListFor("account:bo");
  ASSERT_TRUE(rows && rows->size() == 2);
  EXPECT_EQ((*rows)[0].group_id, "");
  EXPECT_EQ((*rows)[0].sent_at, 100);
  EXPECT_EQ((*rows)[1].group_id, "group:g");
  EXPECT_EQ((*rows)[1].sent_at, 200);
  EXPECT_EQ(Of("account:nobody"), Listed{});
}

TEST_P(OwedCopyConformance, ARowKeptAlreadyStaysAsItIs) {
  ASSERT_TRUE(store_->Put(Row("account:bo", "phone", "m1", 100)));
  ASSERT_TRUE(store_->Put(Row("account:bo", "phone", "m1", 900)));
  const auto rows = store_->ListFor("account:bo");
  ASSERT_TRUE(rows && rows->size() == 1);
  EXPECT_EQ((*rows)[0].sent_at, 100);
}

TEST_P(OwedCopyConformance, ARowThatNamesNobodyIsNotKept) {
  EXPECT_FALSE(store_->Put(Row("", "phone", "m1", 100)));
  EXPECT_FALSE(store_->Put(Row("account:bo", "", "m1", 100)));
  EXPECT_FALSE(store_->Put(Row("account:bo", "phone", "", 100)));
  const auto accounts = store_->ListAccounts();
  ASSERT_TRUE(accounts);
  EXPECT_TRUE(accounts->empty());
}

TEST_P(OwedCopyConformance, ForgettingTakesThatRowAlone) {
  for (const char* device : {"laptop", "phone"}) {
    ASSERT_TRUE(store_->Put(Row("account:bo", device, "m1", 100)));
    ASSERT_TRUE(store_->Put(Row("account:bo", device, "m2", 200)));
  }
  ASSERT_TRUE(store_->Put(Row("account:cy", "phone", "m1", 100)));
  ASSERT_TRUE(store_->Forget(Row("account:bo", "phone", "m1", 0))); // whatever its time
  EXPECT_EQ(Of("account:bo"), (Listed{"laptop m1", "laptop m2", "phone m2"}));
  EXPECT_EQ(Of("account:cy"), (Listed{"phone m1"}));
  ASSERT_TRUE(store_->Forget(Row("account:bo", "phone", "m1", 0))) << "gone already";
}

TEST_P(OwedCopyConformance, TheAccountsWithRowsAreEachListedOnce) {
  ASSERT_TRUE(store_->Put(Row("account:cy", "phone", "m1", 100)));
  ASSERT_TRUE(store_->Put(Row("account:bo", "phone", "m1", 100)));
  ASSERT_TRUE(store_->Put(Row("account:bo", "laptop", "m1", 100)));
  auto accounts = store_->ListAccounts();
  ASSERT_TRUE(accounts);
  std::sort(accounts->begin(), accounts->end());
  EXPECT_EQ(*accounts, (Listed{"account:bo", "account:cy"}));
}

TEST_P(OwedCopyConformance, WhatIsOlderGoes) {
  ASSERT_TRUE(store_->Put(Row("account:bo", "phone", "m1", 100)));
  ASSERT_TRUE(store_->Put(Row("account:bo", "phone", "m2", 200)));
  ASSERT_TRUE(store_->ForgetBefore(200));
  EXPECT_EQ(Of("account:bo"), (Listed{"phone m2"}));
}

TEST_P(OwedCopyConformance, ADeviceKeepsItsNewest) {
  for (size_t n = 0; n < kMaxOwedToDevice; ++n) {
    ASSERT_TRUE(store_->Put(Row("account:bo", "phone", Numbered("m", n), static_cast<int64_t>(1000 + n))));
  }
  ASSERT_TRUE(store_->Put(Row("account:bo", "laptop", "other", 1)));
  EXPECT_EQ(Of("account:bo").size(), kMaxOwedToDevice + 1);
  ASSERT_TRUE(store_->Put(Row("account:bo", "phone", "newest", 9000)));
  Listed left = Of("account:bo");
  EXPECT_EQ(left.size(), kMaxOwedToDevice + 1);
  EXPECT_EQ(left.front(), "laptop other") << "another device's are not counted";
  EXPECT_EQ(left[1], "phone " + Numbered("m", 1));
  EXPECT_EQ(left.back(), "phone newest");
  ASSERT_TRUE(store_->Put(Row("account:bo", "phone", "ancient", 2)));
  EXPECT_EQ(Of("account:bo"), left) << "older than all it keeps: not kept";
}

TEST_P(OwedCopyConformance, AllTogetherKeepTheNewest) {
  const auto account = [](const size_t n) { return Numbered("account:", n / kMaxOwedToDevice); };
  for (size_t n = 0; n < kMaxOwedCopies; ++n) {
    ASSERT_TRUE(store_->Put(Row(account(n), "phone", Numbered("m", n), static_cast<int64_t>(1000 + n))));
  }
  EXPECT_EQ(Of(account(0)).size(), kMaxOwedToDevice);
  ASSERT_TRUE(store_->Put(Row("account:new", "phone", "newest", 90'000)));
  Listed first = Of(account(0));
  EXPECT_EQ(first.size(), kMaxOwedToDevice - 1);
  EXPECT_EQ(first.front(), "phone " + Numbered("m", 1));
  EXPECT_EQ(Of(account(kMaxOwedCopies - 1)).size(), kMaxOwedToDevice);
  EXPECT_EQ(Of("account:new").size(), 1u);
}

} // namespace pp::conversation
