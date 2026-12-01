//
// Copyright (C) 2020 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "absl/base/log_severity.h"
#include "absl/cleanup/cleanup.h"
#include "absl/log/log.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "absl/strings/str_replace.h"

#include "android/base/bazel_info.h"
#include "android/base/testing/test_temp_dir.h"

#include "goldfish/file/file.h"
#include "goldfish/file/file_atomic.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <stdlib.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "common/libs/fs/shared_fd.h"
#include "common/libs/fs/shared_select.h"
#include "common/libs/utils/files.h"
#include "host/commands/modem_simulator/channel_monitor.h"
#include "host/commands/modem_simulator/device_config.h"
#include "host/commands/modem_simulator/misc_service.h"
#include "host/commands/modem_simulator/modem_simulator.h"

namespace fs = std::filesystem;

using namespace cuttlefish;

class ModemServiceTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    {
        const char* kBazelPath = "goldfish+/emulator/modem_simulator/files/iccprofile_for_sim0.xml";
        const fs::path data_path =
                std::filesystem::path(android::base::Bazel::RunfilesPath(kBazelPath)).parent_path();
        const fs::path copy_path = tmp_config_dir_.Path() / "files";
        ASSERT_TRUE(android::base::file::cp_recursive(data_path, copy_path, false).ok());
        cuttlefish::modem::DeviceConfig::SetBasePath(copy_path);
    }

    cuttlefish::SharedFD ril_shared_fd, modem_shared_fd;
    if (!SharedFD::SocketPair(AF_LOCAL, SOCK_STREAM, 0, &ril_shared_fd,
                              &modem_shared_fd)) {
      LOG(ERROR) << "Unable to create client socket pair: " << strerror(errno);
    }
    ASSERT_TRUE(ril_shared_fd->IsOpen());
    ASSERT_TRUE(modem_shared_fd->IsOpen());

    NvramConfig::InitNvramConfigService(1, std::nullopt);

    ril_side_ = new Client(ril_shared_fd);
    modem_side_ = new Client(modem_shared_fd);
    modem_simulator_ = new ModemSimulator(0);

    cuttlefish::SharedFD server;
    auto channel_monitor =
        std::make_unique<ChannelMonitor>(*modem_simulator_, server);
    modem_simulator_->Initialize(std::move(channel_monitor));
  }

  static void TearDownTestSuite() {
    delete ril_side_;
    delete modem_side_;
    delete modem_simulator_;
  };

  void SendCommand(std::string command, std::string prefix = "") {
    command_prefix_ = prefix;
    modem_simulator_->DispatchCommand(*modem_side_, command);
  }

  // Sends |command| and returns its answer: the lines that start with |prefix|
  // (every line when it is empty), followed by the final result code.
  std::vector<std::string> Exchange(const std::string& command,
                                    const std::string& prefix) {
    std::vector<std::string> response;
    SendCommand(command, prefix);
    ReadCommandResponse(response);
    return response;
  }

  // Starts a second simulator from the SIM profile as it is on disk, the way
  // the next launch of the emulator does.
  static void StartSimulatorFromSavedSimProfile() {
    ModemSimulator simulator(0);
    simulator.Initialize(
        std::make_unique<ChannelMonitor>(simulator, cuttlefish::SharedFD()));
  }

  // Replaces the SIM profile on disk. The running simulator keeps the profile
  // it has loaded.
  static void WriteSimProfile(const fs::path& profile,
                              const std::string& content) {
    const absl::Status rm_status = android::base::file::rm(profile);
    ASSERT_TRUE(rm_status.ok()) << rm_status;
    const absl::Status write_status =
        android::base::file::CreatePrivateFileExclusive(profile, content);
    ASSERT_TRUE(write_status.ok()) << write_status;
  }

  // Self-contained simulator and socket pair so state-mutating tests do not
  // pollute the shared fixture or race with its background ThreadLooper timers.
  class IsolatedModem {
   public:
    explicit IsolatedModem(ModemServiceTest& fixture) : fixture_(fixture) {
      cuttlefish::SharedFD ril_fd, modem_fd;
      EXPECT_TRUE(
          SharedFD::SocketPair(AF_LOCAL, SOCK_STREAM, 0, &ril_fd, &modem_fd));
      EXPECT_TRUE(ril_fd->IsOpen());
      EXPECT_TRUE(modem_fd->IsOpen());
      ril_side_ = std::make_unique<Client>(ril_fd);
      modem_side_ = std::make_unique<Client>(modem_fd);
      simulator_ = std::make_unique<ModemSimulator>(0);
      simulator_->Initialize(std::make_unique<ChannelMonitor>(
          *simulator_, cuttlefish::SharedFD()));
    }

    void Send(std::string command) {
      simulator_->DispatchCommand(*modem_side_, command);
    }

    std::vector<std::string> Exchange(const std::string& command,
                                      const std::string& prefix) {
      fixture_.command_prefix_ = prefix;
      Send(command);
      std::vector<std::string> response;
      fixture_.ReadCommandResponseFrom(*ril_side_, response);
      return response;
    }

   private:
    ModemServiceTest& fixture_;
    std::unique_ptr<Client> ril_side_;
    std::unique_ptr<Client> modem_side_;
    std::unique_ptr<ModemSimulator> simulator_;
  };

  void ReadCommandResponse(std::vector<std::string>& response) {
    ReadCommandResponseFrom(*ril_side_, response);
  }

  void ReadCommandResponseFrom(Client& ril_side,
                               std::vector<std::string>& response) {
    do {
      std::vector<char> buffer(4096);  // kMaxCommandLength
      auto bytes_read =
          ril_side.client_read_fd_->Read(buffer.data(), buffer.size());
      if (bytes_read <= 0) {
        // Close here to ensure the other side gets reset if it's still
        // connected
        ril_side.Close();
        LOG(WARNING) << "Detected close from the other side";
        break;
      }

      std::string& incomplete_command = ril_side.incomplete_command;

      // Add the incomplete command from the last read
      auto commands = std::string{incomplete_command.data()};
      commands.append(buffer.data());

      incomplete_command.clear();
      incomplete_command.resize(0);

      // replacing '\n' with '\r'
      commands = absl::StrReplaceAll(commands, {{"\n", "\r"}});

      // split into commands and dispatch
      size_t pos = 0, r_pos = 0;  // '\r' or '\n'
      while (r_pos != std::string::npos) {
        r_pos = commands.find('\r', pos);
        if (r_pos != std::string::npos) {
          auto command = commands.substr(pos, r_pos - pos);
          if (command.size() > 0) {  // "\r\r" ?
            VLOG(1) << "AT< " << command;
            if (IsFinalResponseSuccess(command) || IsFinalResponseError(command)) {
              response.push_back(command);
              return;
            } else if (IsIntermediateResponse(command)) {
              response.push_back(command);
            } else {
              ; // Ignore unsolicited command
            }
          }
          pos = r_pos + 1;  // skip '\r'
        } else if (pos < commands.length()) {  // incomplete command
          incomplete_command = commands.substr(pos);
          VLOG(1) << "incomplete command: " << incomplete_command;
        }
      }
    } while (true);

    // read response
  }

  inline bool IsFinalResponseSuccess(std::string response) {
    auto iter = kFinalResponseSuccess.begin();
    for (; iter != kFinalResponseSuccess.end(); ++iter) {
      if (*iter == response) {
        return true;
      }
    }

    return false;
  }

  inline bool IsFinalResponseError(std::string response) {
    auto iter = kFinalResponseError.begin();
    for (; iter != kFinalResponseError.end(); ++iter) {
      if (response.compare(0, iter->size(), *iter) == 0) {
        return true;
      }
    }

    return false;
  }

  inline bool IsIntermediateResponse(std::string response) {
    if (response.compare(0, command_prefix_.size(), command_prefix_) == 0) {
      return true;
    }

    return false;
  }

  int openLogicalChannel(std::string& name) {
    // Create and send command
    std::string command = "AT+CCHO=";
    command.append(name);
    std::vector<std::string> response;
    SendCommand(command);
    ReadCommandResponse(response);
    int channel = std::stoi(response[0]);
    return channel;
  }

  bool closeLogicalChannel(int channel) {
    std::string command = "AT+CCHC=";
    command += std::to_string(channel);
    std::vector<std::string> response;
    SendCommand(command);
    ReadCommandResponse(response);
    std::string expect = "+CCHC";
    return (response[0].compare(0, expect.size(), expect) == 0);
  }

  const std::vector<std::string> kFinalResponseSuccess = {"OK", "CONNECT", "> "};
  const std::vector<std::string> kFinalResponseError = {
      "ERROR",
      "+CMS ERROR:",
      "+CME ERROR:",
      "NO CARRIER", /* sometimes! */
      "NO ANSWER",
      "NO DIALTONE",
  };

  static android::base::TestTempDir tmp_config_dir_;
  static Client* ril_side_;
  static Client* modem_side_;
  static ModemSimulator* modem_simulator_;

  // For distinguishing the response from command response or unsolicited command
  std::string command_prefix_;
};

android::base::TestTempDir ModemServiceTest::tmp_config_dir_{"modem_simulator"};
ModemSimulator* ModemServiceTest::modem_simulator_ = nullptr;
Client* ModemServiceTest::ril_side_ = nullptr;
Client* ModemServiceTest::modem_side_ = nullptr;

TEST(MiscServiceTest, FixTimeZoneEscapesEverySlash) {
  std::string timezone = "America/Argentina/Buenos_Aires";
  MiscService::FixTimeZone(timezone);
  EXPECT_EQ(timezone, "America!Argentina!Buenos_Aires");
}

/* Sim Service Test */
TEST_F(ModemServiceTest, GetIccCardStatus) {
  const char *expects[]  = {"+CPIN: READY",
                            "OK"};

  std::string command = "AT+CPIN?";
  std::vector<std::string> response;
  SendCommand(command, "+CPIN:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  ASSERT_STREQ(response[0].c_str(), expects[0]);
  ASSERT_STREQ(response[1].c_str(), expects[1]);
}

TEST_F(ModemServiceTest, ChangeOrEnterPIN) {
  std::vector<std::string> commands = {"AT+CPIN=1234,0000",
                                       "AT+CPIN=1111,2222",};
  std::vector<std::string> expects  = {"OK",
                                       "+CME ERROR: 16",};
  std::vector<std::string> response;
  auto expects_iter = expects.begin();
  for (auto iter = commands.begin(); iter != commands.end(); ++iter, ++expects_iter) {
    SendCommand(*iter);
    ReadCommandResponse(response);
    ASSERT_STREQ(response[0].c_str(), (*expects_iter).c_str());
    response.clear();
  }
}

TEST_F(ModemServiceTest, SIM_IO) {
  std::vector<std::string> commands = {"AT+CRSM=192,12258,0,0,15",
                                       "AT+CRSM=192,28436,0,0,15",
                                       "AT+CRSM=220,28618,1,4,5,0000000000"};
  std::vector<std::string> expects  = {"+CRSM: 144,0,62178202412183022FE28A01058B032F06038002000A880110",
                                       "+CRSM: 106,130",
                                       "+CRSM: 144,0"};

  std::vector<std::string> response;
  auto expects_iter = expects.begin();
  for (auto iter = commands.begin(); iter != commands.end(); ++iter, ++expects_iter) {
    SendCommand(*iter);
    ReadCommandResponse(response);
    ASSERT_EQ(response.size(), 2);
    ASSERT_STREQ(response[0].c_str(), (*expects_iter).c_str());
    response.clear();
  }
}

TEST_F(ModemServiceTest, GetIMSI) {
  std::string command = "AT+CIMI";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  const char *expect = "311740123456789";
  ASSERT_STREQ(response[0].c_str(),expect);
}

TEST_F(ModemServiceTest, GetIccId) {
  std::string command = "AT+CICCID";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  const char *expect = "89860318640220133897";
  ASSERT_STREQ(response[0].c_str(),expect);
}

TEST_F(ModemServiceTest, FacilityLock) {
  std::vector<std::string> commands =
        { "AT+CLCK=\"FD\",2,"",7",
          "AT+CLCK=\"SC\",2,"",7",
          "AT+CLCK=\"SC\",1,\"1234\",7",
          "AT+CLCK=\"SC\",1,\"023000\",7"
  };
  std::vector<std::string> expects =
        { "+CLCK: 0",
          "+CLCK: 0",
          "+CME ERROR: 16",
          "+CME ERROR: 16"
  };
  std::vector<std::string> response;
  auto expects_iter = expects.begin();
  for (auto iter = commands.begin(); iter != commands.end(); ++iter, ++expects_iter) {
    SendCommand(*iter);
    ReadCommandResponse(response);
    ASSERT_STREQ(response[0].c_str(), (*expects_iter).c_str());
    response.clear();
  }
}

TEST_F(ModemServiceTest, OpenLogicalChannel) {
  std::string command= "A000000063504B43532D3135";
  int firstChannel = openLogicalChannel(command);
  ASSERT_EQ(firstChannel, 1);

  command= "A000000063504B43532D3135";
  int secondChannel = openLogicalChannel(command);
  ASSERT_GE(secondChannel, 1);

  closeLogicalChannel(firstChannel);
  closeLogicalChannel(secondChannel);
}

TEST_F(ModemServiceTest, CloseLogicalChannel) {
  std::string command= "A000000063504B43532D3135";
  int channel = openLogicalChannel(command);
  ASSERT_EQ(channel, 1);

  ASSERT_FALSE(closeLogicalChannel(channel + 3));
  ASSERT_TRUE(closeLogicalChannel(channel));
}

TEST_F(ModemServiceTest, TransmitLogicalChannel) {
  std::string command= "A000000063504B43532D3135";
  int channel = openLogicalChannel(command);
  ASSERT_EQ(channel, 1);
  command = "AT+CGLA=";
  command += channel;
  command += ",10,80caff4000";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  const char *expect = "+CME ERROR: 21";
  ASSERT_STREQ(response[0].c_str(),expect);
  ASSERT_TRUE(closeLogicalChannel(channel));
}

/* Network Service Test */
TEST_F(ModemServiceTest, testRadioPowerReq) {
  std::string command = "AT+CFUN?";
  std::vector<std::string> response;
  SendCommand(command, "+CFUN:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testSetRadioPower) {
  std::string command = "AT+CFUN=1";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 1);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testSignalStrength) {
  std::string command = "AT+CSQ";
  std::vector<std::string> response;
  SendCommand(command, "+CSQ:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testQueryNetworkSelectionMode) {
  std::string command = "AT+COPS?";
  std::vector<std::string> response;
  SendCommand(command, "+COPS:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testRequestOperator) {
  std::string command = "AT+COPS=3,0;+COPS?;+COPS=3,1;+COPS?;+COPS=3,2;+COPS?";
  std::vector<std::string> response;
  SendCommand(command, "+COPS:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 4);
}

TEST_F(ModemServiceTest, testVoiceNetworkRegistration) {
  std::string command = "AT+CREG?";
  std::vector<std::string> response;
  SendCommand(command, "+CREG:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testDataNetworkRegistration) {
  std::string command = "AT+CGREG?";
  std::vector<std::string> response;
  SendCommand(command, "+CGREG:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testDataNetworkRegistrationWithLte2) {
  std::string command = "AT+CEREG?";
  std::vector<std::string> response;
  SendCommand(command, "+CEREG:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testGetPreferredNetworkType) {
  std::string command = "AT+CTEC?";
  std::vector<std::string> response;
  SendCommand(command, "+CTEC:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testQuerySupportedTechs) {
  std::string command = "AT+CTEC=?";
  std::vector<std::string> response;
  SendCommand(command, "+CTEC:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testSetPreferredNetworkType) {
  std::string command = "AT+CTEC=1,\"201\"";
  std::vector<std::string> response;
  SendCommand(command, "+CTEC:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

/* Call Service Test */
TEST_F(ModemServiceTest, testCurrentCalls) {
  std::string command = "AT+CLCC";
  std::vector<std::string> response;
  SendCommand(command, "+CLCC:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 1);
}

TEST_F(ModemServiceTest, testHangup) {
  for (int i = 0; i < 5; i ++) {
    std::stringstream ss;
    ss.clear();
    ss << "AT+CHLD=" << i;
    SendCommand(ss.str());
  }
  std::vector<std::string> response;
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 1);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testMute) {
  std::string command = "AT+CMUT=1";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 1);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testSendDtmf) {
  std::string command = "AT+VTS=1";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 1);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testExitEmergencyMode) {
  std::string command = "AT+WSOS=0";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 1);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

/* Data Service Test */
TEST_F(ModemServiceTest, SetPDPContext) {
  std::string command = "AT+CGDCONT=1,\"IPV4V6\",\"ctlte\",,0,0";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 1);
  ASSERT_STREQ(response.at(0).c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, QueryPDPContextList) {
  for (int i = 1; i < 5; i ++) {
    std::stringstream ss;
    ss.clear();
    ss << "AT+CGDCONT=" << i << ",\"IPV4V6\",\"ctlte\",,0,0";
    SendCommand(ss.str());
  }
  std::string command = "AT+CGDCONT?";
  std::vector<std::string> response;
  SendCommand(command, "+CGDCONT:");
  ReadCommandResponse(response);
  const char *result = response[response.size() - 1].c_str();
  ASSERT_EQ(response.size(), 1);
  ASSERT_STREQ(result, kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, ActivateDataCall) {
  std::string command = "AT+CGACT= 1,0";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  const char *result = response[0].c_str();
  ASSERT_STREQ(result, kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, QueryDataCallList) {
  std::string command = "AT+CGACT?";
  std::vector<std::string> response;
  SendCommand(command, "+CGACT:");
  ReadCommandResponse(response);
  const char *result = response[response.size() - 1].c_str();
  ASSERT_STREQ(result, kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, ReadDynamicParamTrue) {
  std::string command = "AT+CGCONTRDP=1";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  const char *result = response[response.size() - 1].c_str();
  ASSERT_STREQ(result, kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, ReadDynamicParamFalse) {
  std::string command = "AT+CGCONTRDP=10";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  const char *result = response[response.size() - 1].c_str();
  const char *expect = "+CME ERROR: 21";
  ASSERT_STREQ(result, expect);
}

TEST_F(ModemServiceTest, EnterDataState) {
  std::string command = "AT+CGDATA=1,1";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  const char *result = response[response.size() - 1].c_str();
  ASSERT_STREQ(result, kFinalResponseSuccess[1].c_str());
}

/* SMS Service Test */
TEST_F(ModemServiceTest, SendSMS) {
  std::string command = "AT+CMGS=35";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  const char *result = response[response.size() - 1].c_str();
  const char *expect = "> ";
  ASSERT_STREQ(result, expect);
  command = "0001000D91688118109844F0000017AFD7903AB55A9BBA69D639D4ADCBF99E3DCCAE9701^Z";
  //command += '\032';
  SendCommand(command);
  ReadCommandResponse(response);
  // TODO (bohu) for some reason the following asserts fail, fix them
  // ASSERT_EQ(response.size(), 3);
  // ASSERT_STREQ(response[response.size() - 1].c_str(),
  // kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, WriteSMSToSim) {
  std::string command = "AT+CMGW=24,3";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  const char *result = response[response.size() - 1].c_str();
  const char *expect = "> ";
  ASSERT_STREQ(result, expect);
  command = "00240B815123106351F100000240516054410005C8329BFD06^Z";
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 3);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, SMSAcknowledge) {
  std::string command = "AT+CNMA=1";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  const char *result = response[response.size() - 1].c_str();
  ASSERT_STREQ(result, kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, DeleteSmsOnSimTure) {
  std::string command = "AT+CMGD=1";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  const char *result = response[0].c_str();
  ASSERT_STREQ(result, kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, DeleteSmsOnSimFalse) {
  std::string command = "AT+CMGD=1";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  const char *result = response[0].c_str();
  const char *expect = "+CME ERROR: 21";
  ASSERT_STREQ(result, expect);
}

TEST_F(ModemServiceTest, SetBroadcastConfig) {
  std::string command = "AT+CSCB=0,\"4356\",\"0-255\"";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  const char *result = response[0].c_str();
  ASSERT_STREQ(result, kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, GetBroadcastConfig) {
  std::string command = "AT+CSCB?";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  const char *result = response[response.size() - 1].c_str();
  ASSERT_STREQ(result, kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, SetSmscAddress) {
  std::string command = "AT+CSCA=\"91688115667566F4\",16";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 1);
  const char *result = response[response.size() - 1].c_str();
  ASSERT_STREQ(result, kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, GetSmscAddress) {
  std::string command = "AT+CSCA?";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  const char *result = response[response.size() - 1].c_str();
  ASSERT_STREQ(result, kFinalResponseSuccess[0].c_str());
}

/* SUP Service Test */
TEST_F(ModemServiceTest, testUSSD) {
  std::string command = "AT+CUSD=1";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 1);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testCLIR) {
  std::string command = "AT+CLIR=2";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 1);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testQueryCLIR) {
  std::string command = "AT+CLIR?";
  std::vector<std::string> response;
  SendCommand(command, "+CLIR:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
}

TEST_F(ModemServiceTest, testCallWaiting) {
  std::string command = "AT+CCWA";
  std::vector<std::string> response;
  SendCommand(command, "+CCWA:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 1);
  ASSERT_STREQ(response[response.size() - 1].c_str(), kFinalResponseSuccess[0].c_str());
}

TEST_F(ModemServiceTest, testCLIP) {
  std::string command = "AT+CLIP?";
  std::vector<std::string> response;
  SendCommand(command, "+CLIP:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
}

TEST_F(ModemServiceTest, testCallForward) {
  std::string command = "AT+CCFCU=1,1,2,145,\"10086\"";
  std::vector<std::string> response;
  SendCommand(command, "+CCFCU:");
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 1);
}

/* STK Service Test */
TEST_F(ModemServiceTest, ReportStkServiceIsRunning) {
  std::string command = "AT+CUSATD?";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  const char *result = response[0].c_str();
  const char *expect = "+CUSATD: 0,1";
  ASSERT_STREQ(result, expect);
}

TEST_F(ModemServiceTest, SendEnvelope) {
  std::string command = "AT+CUSATT=\"810301250002028281830100\"";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  const char *result = response[0].c_str();
  const char *expect = "+CUSATT: 0";
  ASSERT_STREQ(result, expect);
}

TEST_F(ModemServiceTest, GetSendTerminalResponseToSim) {
  std::string command = "AT+CUSATE=\"D3078202018190014E\"";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  const char *result = response[0].c_str();
  const char *expect = "+CUSATE: 0";
  ASSERT_STREQ(result, expect);
}

/* Misc Service Test */
TEST_F(ModemServiceTest, GetIMEI) {
  std::string command = "AT+CGSN";
  std::vector<std::string> response;
  SendCommand(command);
  ReadCommandResponse(response);
  ASSERT_EQ(response.size(), 2);
  const char *result = response[0].c_str();
  const char *expect = "867400022047199";
  ASSERT_STREQ(result, expect);
}

/* Malformed input. The emulator is built without exceptions, so a call that
 * throws, such as std::stoi on text that is not a number, ends the process:
 * each of these tests takes the test binary down when the simulator does not
 * check what it parses. */

using Lines = std::vector<std::string>;

TEST_F(ModemServiceTest, SendSMSToFourOrElevenCharacterAddress) {
  // A remote port is looked for in addresses of these two lengths. '*' and '#'
  // are valid in an address and arrive as the BCD digits A and B.
  const std::pair<const char*, const char*> messages[] = {
      {"AT+CMGS=13", "0001000481103200000441E19008"},          // 0123
      {"AT+CMGS=13", "00010004811A3200000441E19008"},          // *123
      {"AT+CMGS=17", "0001000B812143650721F300000441E19008"},  // 12345670123
      {"AT+CMGS=17", "0001000B81214365A721F300000441E19008"},  // 1234567*123
  };
  for (const auto& [command, pdu] : messages) {
    SCOPED_TRACE(pdu);
    ASSERT_EQ(Exchange(command, ""), Lines{"> "});
    const Lines response = Exchange(pdu, "+CMGS:");
    ASSERT_EQ(response.size(), 2);
    EXPECT_EQ(response[0].rfind("+CMGS: ", 0), 0) << response[0];
    EXPECT_EQ(response[1], "OK");
  }
}

TEST_F(ModemServiceTest, HangupRejectsMalformedAction) {
  for (const char* command : {"AT+CHLD=", "AT+CHLD=x", "AT+CHLD=?",
                              "AT+CHLD=1x", "AT+CHLD=1-0", "AT+CHLD=1-1",
                              "AT+CHLD=12147483648", "AT+CHLD=199999999999"}) {
    SCOPED_TRACE(command);
    EXPECT_EQ(Exchange(command, ""), Lines{"+CME ERROR: 50"});
  }
}

TEST_F(ModemServiceTest, HangupReleasesTheCallWithTheGivenIndex) {
  IsolatedModem modem(*this);
  ASSERT_EQ(modem.Exchange("AT+CFUN=1", ""), Lines{"OK"});
  ASSERT_EQ(modem.Exchange("AT+CLCC", "+CLCC:"), Lines{"OK"});
  // An incoming call. A remote command gets no answer.
  modem.Send("AT+REMOTECALL=4,0,0,\"5550100\",129");
  const Lines one_call = {"+CLCC: 1,1,4,0,0,5550100,129", "OK"};
  ASSERT_EQ(modem.Exchange("AT+CLCC", "+CLCC:"), one_call);

  EXPECT_EQ(modem.Exchange("AT+CHLD=1x", ""), Lines{"+CME ERROR: 50"});
  EXPECT_EQ(modem.Exchange("AT+CHLD=1-1", ""), Lines{"+CME ERROR: 50"});
  EXPECT_EQ(modem.Exchange("AT+CHLD=12", ""), Lines{"OK"});  // No call 2.
  EXPECT_EQ(modem.Exchange("AT+CLCC", "+CLCC:"), one_call);

  EXPECT_EQ(modem.Exchange("AT+CHLD=11", ""), Lines{"OK"});
  EXPECT_EQ(modem.Exchange("AT+CLCC", "+CLCC:"), Lines{"OK"});
}

TEST_F(ModemServiceTest, SimIoRejectsMissingOrMalformedFileId) {
  for (const char* command :
       {"AT+CRSM=176", "AT+CRSM=242", "AT+CRSM=176,x,0,0,4",
        "AT+CRSM=176,-5,0,0,4", "AT+CRSM=176,2147483648,0,0,4"}) {
    SCOPED_TRACE(command);
    EXPECT_EQ(Exchange(command, ""), Lines{"+CME ERROR: 50"});
  }
}

TEST_F(ModemServiceTest, SetPreferredNetworkTypeRejectsMalformedMask) {
  IsolatedModem modem(*this);
  const Lines before = modem.Exchange("AT+CTEC?", "+CTEC:");
  for (const char* command :
       {"AT+CTEC=0", "AT+CTEC=1,3", "AT+CTEC=1,\"\"", "AT+CTEC=1,\"zz\"",
        "AT+CTEC=1,\"-0\"", "AT+CTEC=1,\"-1\"",
        "AT+CTEC=1,\"80000000\"", "AT+CTEC=1,\"FFFFFFFFF\""}) {
    SCOPED_TRACE(command);
    EXPECT_EQ(modem.Exchange(command, ""), Lines{"+CME ERROR: 50"});
  }
  EXPECT_EQ(modem.Exchange("AT+CTEC?", "+CTEC:"), before);
}

TEST_F(ModemServiceTest, RemoteCommandsIgnoreMalformedArguments) {
  IsolatedModem modem(*this);
  const Lines before = modem.Exchange("AT+CTEC?", "+CTEC:");
  // A remote command gets no answer.
  for (const char* command :
       {"AT+REMOTEREG", "AT+REMOTEREG:", "AT+REMOTEREG:x", "AT+REMOTECTEC",
        "AT+REMOTECTEC: ", "AT+REMOTECTEC: x", "AT+REMOTECTEC: 99999999999",
        "AT+REMOTESIGNAL", "AT+REMOTESIGNAL:", "AT+REMOTESIGNAL:x"}) {
    modem.Send(command);
  }
  EXPECT_EQ(modem.Exchange("AT+CTEC?", "+CTEC:"), before);
}

TEST_F(ModemServiceTest, RemoteCtecSetsPreferredNetworkType) {
  IsolatedModem modem(*this);
  // The host control connection writes a space after the colon.
  modem.Send("AT+REMOTECTEC: 1");
  EXPECT_EQ(modem.Exchange("AT+CTEC?", "+CTEC:"), (Lines{"+CTEC: 1,1", "OK"}));
  modem.Send("AT+REMOTECTEC:32");
  EXPECT_EQ(modem.Exchange("AT+CTEC?", "+CTEC:"),
            (Lines{"+CTEC: 32,20", "OK"}));
}

// EF_AD ends in the length of the MNC, which the simulator reads when it
// starts. The guest can rewrite the file with UPDATE BINARY, and the SIM
// profile outlives the emulator.
TEST_F(ModemServiceTest, StartsAfterGuestRewroteEfAd) {
  const fs::path profile =
      cuttlefish::modem::DeviceConfig::GetFilePath("iccprofile_for_sim0.xml");
  const auto original =
      android::base::file::read_whole_file(profile, /*binary=*/true);
  ASSERT_TRUE(original.ok()) << original.status();
  const absl::Cleanup restore_profile = [&profile, &original]() {
    WriteSimProfile(profile, *original);
  };

  IsolatedModem modem(*this);
  const Lines updated = {"+CRSM: 144,0", "OK"};
  ASSERT_EQ(modem.Exchange("AT+CRSM=214,28589,0,0,4,ZZZZ", "+CRSM:"), updated);
  {
    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, ::testing::_,
                         ::testing::HasSubstr("EF_AD (6FAD)")))
        .Times(1);
    log.StartCapturingLogs();
    StartSimulatorFromSavedSimProfile();
  }
  ASSERT_EQ(modem.Exchange("AT+CRSM=214,28589,0,0,4,00000003", "+CRSM:"),
            updated);
  {
    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, ::testing::_,
                         ::testing::HasSubstr("EF_AD (6FAD)")))
        .Times(0);
    log.StartCapturingLogs();
    StartSimulatorFromSavedSimProfile();
  }
}

TEST_F(ModemServiceTest, StartsWithEmptyOrShortEfAd) {
  const fs::path profile =
      cuttlefish::modem::DeviceConfig::GetFilePath("iccprofile_for_sim0.xml");
  const auto original =
      android::base::file::read_whole_file(profile, /*binary=*/true);
  ASSERT_TRUE(original.ok()) << original.status();
  const absl::Cleanup restore_profile = [&profile, &original]() {
    WriteSimProfile(profile, *original);
  };

  for (const char* ef_ad : {"><", ">3<", ">144,0,-1<"}) {
    SCOPED_TRACE(ef_ad);
    const std::string edited =
        absl::StrReplaceAll(*original, {{">144,0,00000003<", ef_ad}});
    ASSERT_NE(edited, *original);
    ASSERT_NO_FATAL_FAILURE(WriteSimProfile(profile, edited));
    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, ::testing::_,
                         ::testing::HasSubstr("EF_AD (6FAD)")))
        .Times(1);
    log.StartCapturingLogs();
    StartSimulatorFromSavedSimProfile();
  }
}
