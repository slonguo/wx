#include <string>
#include <iostream>
#include <unordered_map>
#include <grpcpp/grpcpp.h>
#include <google/protobuf/util/json_util.h>

#include "apis/cpp/protocol/v1/login.grpc.pb.h"
#include "apps/utils/strings.hpp"
#include "apps/3rd/json.hpp"
#include "apps/login/defs.hpp"

using namespace std;
using nlohmann::json;

using grpc::Channel;
using grpc::ClientContext;
using grpc::Status;

using protocol::login::v1::BasicInfoItem;
using protocol::login::v1::DeviceInfo;

using protocol::login::v1::CommonHeaderReq;
using protocol::login::v1::CommonHeaderResp;

using protocol::login::v1::LoginAPI;
using protocol::login::v1::LoginReq;
using protocol::login::v1::LoginResp;
using protocol::login::v1::LogoutReq;
using protocol::login::v1::LogoutResp;
using protocol::login::v1::RegisterReq;
using protocol::login::v1::RegisterResp;
using protocol::login::v1::UpdateBasicInfoReq;
using protocol::login::v1::UpdateBasicInfoResp;

using google::protobuf::util::MessageToJsonString;
using google::protobuf::util::JsonStringToMessage;

using login::RespCode;

class LoginClient
{
public:
    LoginClient(std::shared_ptr<Channel> channel)
        : stub_(LoginAPI::NewStub(channel))
    {
        reqHandlers = {
            {"register", &LoginClient::onRegister},
            {"login", &LoginClient::onLogin},
            {"update", &LoginClient::onUpdate},
            {"logout", &LoginClient::onLogout},
        };
        printOp.add_whitespace = true;
        // protobuf >= 26 renamed always_print_primitive_fields
        printOp.always_print_fields_with_no_presence = true;
        printOp.preserve_proto_field_names = true;
    }

    void Exec(string cmd, string data)
    {
        auto it = reqHandlers.find(cmd);
        if (it == reqHandlers.end())
        {
            cout << "invalid cmd:" << cmd << endl;
            return;
        }
        (this->*(it->second))(data);
    }

private:
    // Parse a JSON request body of the kind the admin `mock` command
    // produces. Dropping the status (what this used to do) turned a malformed
    // payload into an all-default request that the server then rejected for
    // reasons the client never showed the user.
    template <typename Req>
    bool parseRequest(const string &data, Req *req)
    {
        // JsonStringToMessage returns absl::Status in protobuf 36.x
        const auto status = JsonStringToMessage(data, req, parseOp);
        if (!status.ok())
        {
            cout << "\nbad request json, code:" << status.code() << " , msg:" << status.message() << endl;
            return false;
        }
        return true;
    }

    // Serialize a response for printing. A message that will not serialize
    // still has to be shown, so fall back to the debug string rather than
    // printing nothing.
    template <typename Resp>
    string toJson(const Resp &resp)
    {
        string out;
        if (!MessageToJsonString(resp, &out, printOp).ok())
        {
            out = resp.Utf8DebugString();
        }
        return out;
    }

    void onRegister(string data)
    {
        RegisterReq req;
        if (!parseRequest(data, &req))
        {
            return;
        }
        RegisterResp resp;
        ClientContext ctx;
        Status status = stub_->Register(&ctx, req, &resp);
        cout << "\ngrpc code:" << status.error_code() << " , msg:" << status.error_message() << endl;
        cout << toJson(resp) << endl;
    }

    void onLogin(string data)
    {
        LoginReq req;
        if (!parseRequest(data, &req))
        {
            return;
        }

        ClientContext ctx;
        auto stream = stub_->Login(&ctx, req);
        while(1){
            LoginResp resp;
            if(stream->Read(&resp))
            {
                cout << toJson(resp) << endl;                
                auto header = resp.mutable_header();
                if(header->code()!= RespCode::OK){
                    cout << "login error:[code:" << header->code() << " ][msg:" << header->message() << "]\n";
                    stream->Finish();
                    return;
                }
            }else{
                cout << "stream disconnected" << endl; 
                return;
            }

        }
    }

    void onUpdate(string data)
    {
        UpdateBasicInfoReq req;
        if (!parseRequest(data, &req))
        {
            return;
        }

        UpdateBasicInfoResp resp;
        ClientContext ctx;
        Status status = stub_->UpdateBasicInfo(&ctx, req, &resp);
        cout << "\ngrpc code:" << status.error_code() << " , msg:" << status.error_message() << endl;
        cout << toJson(resp) << endl;
    }

    void onLogout(string data)
    {
        LogoutReq req;
        if (!parseRequest(data, &req))
        {
            return;
        }

        LogoutResp resp;
        ClientContext ctx;
        Status status = stub_->Logout(&ctx, req, &resp);
        cout << "\ngrpc code:" << status.error_code() << " , msg:" << status.error_message() << endl;
        cout << toJson(resp) << endl;
    }


private:
    using func = void (LoginClient::*)(string);
    google::protobuf::util::JsonPrintOptions printOp;
    google::protobuf::util::JsonParseOptions parseOp;


    unique_ptr<LoginAPI::Stub> stub_;
    unordered_map<string, func> reqHandlers;
};



vector<string> quits = {"exit", "quit", "bye"};
vector<string> helps = {"help", "info", "man"};
string defaultAddr = "127.0.0.1:12345";
string _cliPrompt = "cli> ";
string exitPrompt = "Au revoir.\n";
string helpPrompt = "Usage: cmd json_data   \ncmds={login,register,update,logout}, use admin tool to generate JSON data.\n";
string jsonPrompt = "Need json data input, the admin tool might help\n";


int main(int argc, char **argv)
{
    string endpoint = (argc > 1) ? argv[1] : defaultAddr;
    LoginClient client(grpc::CreateChannel(endpoint, grpc::InsecureChannelCredentials()));

    string line, cmd;
    cout << endpoint << endl << helpPrompt;
    while (1)
    {
        std::cout << _cliPrompt;
        // on EOF (Ctrl-D / piped input) getline keeps failing and leaves
        // `line` stale — leaving it to the empty-check below would spin
        // reprinting the prompt forever, so exit the loop here
        if (!std::getline(std::cin, line))
        {
            cout << endl;
            break;
        }
        auto elts = utils::splitByWhitespace(line);
        if (elts.empty())continue;
        string cmd = elts[0];
        utils::toLower(cmd);

        if (utils::in(cmd, quits)) break;
        if (utils::in(cmd, helps)){cout << helpPrompt;continue;}
        if (elts.size() != 2){cout << jsonPrompt;continue;}

        client.Exec(cmd, elts[1]);
    }

    cout << exitPrompt;
    return 0;
}