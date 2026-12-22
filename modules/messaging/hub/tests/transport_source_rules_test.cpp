// Rules the peer transports keep that no behaviour test can see in time, read from their sources: what a reach check
// reads, and where a fetch's caller continues.

#include <gtest/gtest.h>
#include <fstream>
#include <vector>
#include <sstream>
#include <string>

namespace {

/** A source under modules/, its line ends made LF (a Windows checkout has CRLF). Empty when it cannot be read. */
std::string ReadModuleSource(const std::string& relative) {
  std::ifstream in(std::string(PP_COMMS_MODULES_DIR) + "/" + relative, std::ios::binary);
  if (!in) {
    return {};
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  std::string text = buffer.str();
  std::erase(text, '\r');
  return text;
}

/**
 * The definition of `qualified` (e.g. "PeerTargets::Pick") in `source`: from its line to the first "\n}\n" after it
 * (a definition at namespace scope ends there). Empty when it is not found.
 */
std::string FunctionBody(const std::string& source, const std::string& qualified) {
  size_t at = 0;
  while ((at = source.find(qualified + "(", at)) != std::string::npos) {
    const size_t line = source.rfind('\n', at);
    const size_t line_start = line == std::string::npos ? 0 : line + 1;
    // A definition starts its line with its return type, not with a call's indent or a comment.
    if (source[line_start] != ' ' && source[line_start] != '/' && source[line_start] != '*') {
      const size_t end = source.find("\n}\n", at);
      if (end == std::string::npos) {
        return {};
      }
      return source.substr(line_start, end + 3 - line_start);
    }
    at += qualified.size();
  }
  return {};
}

/** From the call `call` in `body` to the end of its statement (the first ");\n" after it). Empty when not found. */
std::string CallStatement(const std::string& body, const std::string& call) {
  const size_t at = body.find(call);
  if (at == std::string::npos) {
    return {};
  }
  const size_t end = body.find(");\n", at);
  return end == std::string::npos ? std::string() : body.substr(at, end + 2 - at);
}

bool Contains(const std::string& text, const std::string& what) {
  return text.find(what) != std::string::npos;
}

/** What a reach check must never do: take the io lane's turn, or read the node past its guest view. */
void ExpectReadsOnlyTheGuest(const std::string& name, const std::string& body) {
  for (const char* forbidden : {"WithIoLock", "RunOnLane", "->Amp()", "Links()", "Reachability()"}) {
    EXPECT_FALSE(Contains(body, forbidden)) << name << " uses " << forbidden;
  }
}

struct ReachRead {
  const char* file;
  const char* function;
  /** What its body must read through. */
  std::vector<const char*> reads;
};

// A reach check (may this peer be asked now?) runs on the caller's thread, often a send's: it reads only what the io
// lane published through the port's guest view (PeerPort::Guest, PeerTargets::Pick), never the lane itself.
TEST(TransportSourceRulesTest, ReachChecksReadOnlyTheGuestsPublishedState) {
  const ReachRead reads[] = {
      {"messaging/attachments/AmpChatBlobTransport.cpp",
       "AmpChatBlobTransport::IsPeerReachable",
       {"Pick(", "->Guest()"}},
      {"messaging/attachments/AmpChatBlobTransport.cpp",
       "AmpChatBlobTransport::FetchChatBlobAsync",
       {"Pick(", "wire.port->Guest()"}},
      {"messaging/attachments/AmpChatBlobTransport.cpp",
       "AmpChatBlobTransport::PushChatBlobAsync",
       {"Pick(", "wire.port->Guest()"}},
      {"messaging/hub/AmpChatHistoryTransport.cpp", "AmpChatHistoryTransport::IsPeerReachable", {"Pick(", "->Guest()"}},
      {"messaging/hub/AmpChatHistoryTransport.cpp",
       "AmpChatHistoryTransport::FetchChatHistoryAsync",
       {"Pick(", "wire.port->Guest()"}},
      {"delivery/AmpDirectChatTransport.cpp", "AmpDirectChatTransport::ReachableKey", {"Pick(", "->Guest()"}},
      {"delivery/AmpDirectChatTransport.cpp", "AmpDirectChatTransport::IsPeerConnected", {"->Guest()"}},
      {"delivery/PeerPort.cpp", "PeerTargets::Pick", {"guest->GetLinkSnapshot("}},
  };
  for (const ReachRead& read : reads) {
    const std::string source = ReadModuleSource(read.file);
    ASSERT_FALSE(source.empty()) << read.file << " not read";
    const std::string body = FunctionBody(source, read.function);
    ASSERT_FALSE(body.empty()) << read.function << " not found in " << read.file;
    for (const char* through : read.reads) {
      EXPECT_TRUE(Contains(body, through)) << read.function << " does not read through " << through;
    }
    ExpectReadsOnlyTheGuest(read.function, body);
  }
}

// A fetch's answer arrives on the io lane (a frame, a timeout, a failed open); its caller may then download from the
// server or decrypt a whole file. Every lane-side completion goes through the one `finish`, which hands the caller's
// continuation to the worker (RunWorker on post_worker_).
TEST(TransportSourceRulesTest, ABlobFetchHandsItsCallerToTheWorker) {
  const std::string source = ReadModuleSource("messaging/attachments/AmpChatBlobTransport.cpp");
  ASSERT_FALSE(source.empty());
  const std::string body = FunctionBody(source, "AmpChatBlobTransport::FetchChatBlobAsync");
  ASSERT_FALSE(body.empty());

  const size_t finish_at = body.find("auto finish =");
  ASSERT_NE(finish_at, std::string::npos) << "no single finish";
  EXPECT_EQ(body.find("auto finish =", finish_at + 1), std::string::npos) << "more than one finish";
  const std::string finish = CallStatement(body.substr(finish_at), "auto finish =");
  EXPECT_TRUE(Contains(finish, "post_worker = post_worker_")) << "finish does not take post_worker_";
  EXPECT_TRUE(Contains(finish, "RunWorker(post_worker")) << "finish does not post the caller's continuation";

  const std::string ask = CallStatement(body, "OpenAndAsk(");
  ASSERT_FALSE(ask.empty()) << "no OpenAndAsk";
  EXPECT_TRUE(Contains(ask, "(*finish)(")) << "OpenAndAsk's completion bypasses finish";
  EXPECT_FALSE(Contains(ask, "on_done")) << "OpenAndAsk's completion calls the caller directly";
}

} // namespace
