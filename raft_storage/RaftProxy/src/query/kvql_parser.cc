#include "raftproxy/query/kvql_parser.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace raftproxy {
namespace {

bool IsDigit(char character) {
  return character >= '0' && character <= '9';
}

bool IsWordStart(char character) {
  return (character >= 'a' && character <= 'z') ||
         (character >= 'A' && character <= 'Z') ||
         character == '_';
}

bool IsWordChar(char character) {
  return IsWordStart(character) || IsDigit(character);
}

bool IsWhitespace(char character) {
  return character == ' ' || character == '\t' ||
         character == '\n' || character == '\r' ||
         character == '\v' || character == '\f';
}

char ToLowerAscii(char character) {
  if (character >= 'A' && character <= 'Z') {
    return static_cast<char>(character - 'A' + 'a');
  }
  return character;
}

bool EqualsIgnoreCase(std::string_view lhs, std::string_view rhs) {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (std::size_t index = 0; index < lhs.size(); ++index) {
    if (ToLowerAscii(lhs[index]) != ToLowerAscii(rhs[index])) {
      return false;
    }
  }
  return true;
}

raftkv::Status MakeError(std::string message) {
  return raftkv::Status::InvalidArgument(std::move(message));
}

struct Token {
  enum class Type {
    kEnd,
    kWord,
    kString,
    kNumber,
    kComma,
    kSemicolon,
  };

  Type type = Type::kEnd;
  // kWord / kNumber 的原始词素，指向输入缓冲区。
  std::string_view text;
  // kString 解码后的内容。
  std::string value;
};

// 按需拉取的迭代式词法分析器：每次调用 Next 仅解析下一个 Token，
// 额外内存 O(1)，避免一次性生成完整 token 数组造成内存放大。
class Lexer {
 public:
  Lexer(std::string_view input, std::size_t max_literal_bytes)
      : input_(input), max_literal_bytes_(max_literal_bytes) {}

  StatusOr<Token> Next() {
    while (index_ < input_.size()) {
      const char character = input_[index_];
      if (IsWhitespace(character)) {
        ++index_;
        continue;
      }
      Token token;
      if (character == ',') {
        token.type = Token::Type::kComma;
        token.text = ",";
        ++index_;
        return token;
      }
      if (character == ';') {
        token.type = Token::Type::kSemicolon;
        token.text = ";";
        ++index_;
        return token;
      }
      if (character == '\'') {
        StatusOr<std::string> value = ReadString();
        if (!value.ok()) {
          return value.status();
        }
        token.type = Token::Type::kString;
        token.value = std::move(value).value();
        return token;
      }
      if (IsDigit(character)) {
        const std::size_t start = index_;
        while (index_ < input_.size() && IsDigit(input_[index_])) {
          ++index_;
        }
        token.type = Token::Type::kNumber;
        token.text = input_.substr(start, index_ - start);
        return token;
      }
      if (IsWordStart(character)) {
        const std::size_t start = index_;
        ++index_;
        while (index_ < input_.size() && IsWordChar(input_[index_])) {
          ++index_;
        }
        token.type = Token::Type::kWord;
        token.text = input_.substr(start, index_ - start);
        return token;
      }
      // 未知字符（包括 +/-/. 等）立即拒绝，避免歧义数字写法。
      if (static_cast<unsigned char>(character) >= 0x80) {
        return MakeError("KVQL 包含非法非 ASCII 字节");
      }
      if (character >= 0x20 && character < 0x7f) {
        std::string message = "KVQL 包含非法字符 '";
        message.push_back(character);
        message.push_back('\'');
        return MakeError(std::move(message));
      }
      return MakeError("KVQL 包含非法控制字符");
    }
    Token end_token;
    end_token.type = Token::Type::kEnd;
    return end_token;
  }

 private:
  // 读取单引号字符串字面量：支持 '' 与有限反斜杠转义。
  StatusOr<std::string> ReadString() {
    std::string value;
    std::size_t position = index_ + 1;
    bool closed = false;
    while (position < input_.size()) {
      const char current = input_[position];
      if (current == '\'') {
        if (position + 1 < input_.size() &&
            input_[position + 1] == '\'') {
          // SQL 双单引号转义。
          if (value.size() >= max_literal_bytes_) {
            return MakeError("字符串字面量超过长度上限");
          }
          value.push_back('\'');
          position += 2;
          continue;
        }
        ++position;
        closed = true;
        break;
      }
      if (current == '\\') {
        if (position + 1 >= input_.size()) {
          return MakeError("字符串字面量末尾存在悬空反斜杠");
        }
        char decoded = '\0';
        switch (input_[position + 1]) {
          case '\'':
            decoded = '\'';
            break;
          case '\\':
            decoded = '\\';
            break;
          case 'n':
            decoded = '\n';
            break;
          case 'r':
            decoded = '\r';
            break;
          case 't':
            decoded = '\t';
            break;
          default:
            return MakeError("不支持的字符串转义序列");
        }
        if (value.size() >= max_literal_bytes_) {
          return MakeError("字符串字面量超过长度上限");
        }
        value.push_back(decoded);
        position += 2;
        continue;
      }
      if (value.size() >= max_literal_bytes_) {
        return MakeError("字符串字面量超过长度上限");
      }
      value.push_back(current);
      ++position;
    }
    if (!closed) {
      return MakeError("字符串字面量未闭合");
    }
    index_ = position;
    return value;
  }

  std::string_view input_;
  std::size_t max_literal_bytes_ = 0;
  std::size_t index_ = 0;
};

// 线性语法解析器：按需从词法层拉取 token，不使用递归。
class Parser {
 public:
  Parser(std::string_view input, std::size_t max_literal_bytes)
      : lexer_(input, max_literal_bytes) {}

  StatusOr<KvqlStatement> Parse() {
    raftkv::Status status = Advance();
    if (!status.ok()) {
      return status;
    }
    if (current_.type == Token::Type::kEnd) {
      return MakeError("KVQL 语句为空");
    }
    if (current_.type != Token::Type::kWord) {
      return MakeError("KVQL 语句必须以 GET/SCAN/SELECT 关键字开头");
    }

    KvqlStatement statement;
    if (EqualsIgnoreCase(current_.text, "get")) {
      status = Advance();
      if (!status.ok()) {
        return status;
      }
      StatusOr<KvqlStatement> parsed = ParseGet();
      if (!parsed.ok()) {
        return parsed.status();
      }
      statement = std::move(parsed).value();
    } else if (EqualsIgnoreCase(current_.text, "scan")) {
      status = Advance();
      if (!status.ok()) {
        return status;
      }
      StatusOr<KvqlStatement> parsed = ParseScan();
      if (!parsed.ok()) {
        return parsed.status();
      }
      statement = std::move(parsed).value();
    } else if (EqualsIgnoreCase(current_.text, "select")) {
      status = Advance();
      if (!status.ok()) {
        return status;
      }
      StatusOr<KvqlStatement> parsed = ParseSelect();
      if (!parsed.ok()) {
        return parsed.status();
      }
      statement = std::move(parsed).value();
    } else {
      return MakeError(
          "不支持的 KVQL 语句（拒绝写语句），仅支持只读 GET/SCAN/SELECT");
    }

    // 允许可选末尾单个分号，其后不得再有任何 token。
    if (current_.type == Token::Type::kSemicolon) {
      status = Advance();
      if (!status.ok()) {
        return status;
      }
    }
    if (current_.type != Token::Type::kEnd) {
      return MakeError("KVQL 不允许多语句或尾随内容");
    }
    return statement;
  }

 private:
  // 拉取下一个 token；词法错误直接以状态返回。
  raftkv::Status Advance() {
    StatusOr<Token> next = lexer_.Next();
    if (!next.ok()) {
      return next.status();
    }
    current_ = std::move(next).value();
    return raftkv::Status::OK();
  }

  // 匹配必需关键字；不匹配时返回给定错误，匹配后推进到下一个 token。
  raftkv::Status ExpectWord(std::string_view keyword,
                            std::string_view error_message) {
    if (current_.type != Token::Type::kWord ||
        !EqualsIgnoreCase(current_.text, keyword)) {
      return MakeError(std::string(error_message));
    }
    return Advance();
  }

  // 尝试匹配可选关键字；匹配成功则推进到下一个 token。
  StatusOr<bool> MatchWord(std::string_view keyword) {
    if (current_.type != Token::Type::kWord ||
        !EqualsIgnoreCase(current_.text, keyword)) {
      return false;
    }
    raftkv::Status status = Advance();
    if (!status.ok()) {
      return status;
    }
    return true;
  }

  StatusOr<bool> TakeString(std::string* value) {
    if (current_.type != Token::Type::kString) {
      return false;
    }
    *value = std::move(current_.value);
    raftkv::Status status = Advance();
    if (!status.ok()) {
      return status;
    }
    return true;
  }

  // 解析 LIMIT 数字：仅接受 1..kMaxKvqlScanLimit，拒绝前导零与溢出。
  raftkv::Status ParseLimit(std::size_t* limit) {
    if (current_.type != Token::Type::kNumber) {
      return MakeError(
          "LIMIT 必须为 1 到 " +
          std::to_string(kMaxKvqlScanLimit) + " 之间的正整数");
    }
    const std::string_view digits = current_.text;
    if (digits.size() > 1 && digits[0] == '0') {
      return MakeError("LIMIT 不允许前导零");
    }
    std::size_t value = 0;
    for (const char character : digits) {
      const std::size_t digit =
          static_cast<std::size_t>(character - '0');
      // 在累乘前检查是否超过上限或发生 size_t 溢出。
      if (value > (kMaxKvqlScanLimit - digit) / 10) {
        return MakeError(
            "LIMIT 超出允许范围（1 到 " +
            std::to_string(kMaxKvqlScanLimit) + "）");
      }
      value = value * 10 + digit;
    }
    if (value == 0) {
      return MakeError("LIMIT 必须大于等于 1");
    }
    *limit = value;
    return Advance();
  }

  StatusOr<KvqlStatement> ParseGet() {
    KvqlStatement statement;
    statement.type = KvqlStatementType::kGet;
    StatusOr<bool> taken = TakeString(&statement.key);
    if (!taken.ok()) {
      return taken.status();
    }
    if (!taken.value()) {
      return MakeError("GET 需要单引号字符串 key 参数");
    }
    if (statement.key.empty()) {
      return MakeError("GET 的 key 不能为空");
    }
    return statement;
  }

  StatusOr<KvqlStatement> ParseScan() {
    KvqlStatement statement;
    statement.type = KvqlStatementType::kScan;
    StatusOr<bool> taken = TakeString(&statement.key);
    if (!taken.ok()) {
      return taken.status();
    }
    if (!taken.value()) {
      return MakeError("SCAN 需要单引号字符串 prefix 参数");
    }
    if (statement.key.empty()) {
      return MakeError("SCAN 的 prefix 不能为空");
    }
    raftkv::Status status = ExpectWord(
        "limit", "SCAN 语句必须指定 LIMIT <n>");
    if (!status.ok()) {
      return status;
    }
    std::size_t limit = 0;
    status = ParseLimit(&limit);
    if (!status.ok()) {
      return status;
    }
    statement.limit = limit;
    statement.has_limit = true;
    return statement;
  }

  StatusOr<KvqlStatement> ParseSelect() {
    KvqlStatement statement;
    statement.type = KvqlStatementType::kSelect;
    raftkv::Status status = ExpectWord(
        "key", "SELECT 语句必须精确指定字段 key, value");
    if (!status.ok()) {
      return status;
    }
    if (current_.type != Token::Type::kComma) {
      return MakeError("SELECT 语句必须精确指定字段 key, value");
    }
    status = Advance();
    if (!status.ok()) {
      return status;
    }
    status = ExpectWord(
        "value", "SELECT 语句必须精确指定字段 key, value");
    if (!status.ok()) {
      return status;
    }
    status = ExpectWord("from", "SELECT 缺少 FROM 子句");
    if (!status.ok()) {
      return status;
    }
    status = ExpectWord("kv", "SELECT 仅支持 FROM kv 表");
    if (!status.ok()) {
      return status;
    }
    status = ExpectWord("where", "SELECT 缺少 WHERE 子句");
    if (!status.ok()) {
      return status;
    }
    status = ExpectWord(
        "key", "SELECT 的 WHERE 条件必须为 key BETWEEN ...");
    if (!status.ok()) {
      return status;
    }
    status = ExpectWord(
        "between", "SELECT 的 WHERE 条件必须为 key BETWEEN ...");
    if (!status.ok()) {
      return status;
    }
    StatusOr<bool> taken = TakeString(&statement.key);
    if (!taken.ok()) {
      return taken.status();
    }
    if (!taken.value()) {
      return MakeError("BETWEEN 缺少起始字符串边界");
    }
    status = ExpectWord("and", "BETWEEN 缺少 AND 子句");
    if (!status.ok()) {
      return status;
    }
    taken = TakeString(&statement.end_key);
    if (!taken.ok()) {
      return taken.status();
    }
    if (!taken.value()) {
      return MakeError("BETWEEN 缺少结束字符串边界");
    }
    if (statement.key.empty() || statement.end_key.empty()) {
      return MakeError("BETWEEN 边界字符串不能为空");
    }
    if (statement.key >= statement.end_key) {
      return MakeError("BETWEEN 区间非法：起始 key 必须小于结束 key");
    }

    StatusOr<bool> matched = MatchWord("limit");
    if (!matched.ok()) {
      return matched.status();
    }
    if (matched.value()) {
      std::size_t limit = 0;
      status = ParseLimit(&limit);
      if (!status.ok()) {
        return status;
      }
      statement.limit = limit;
      statement.has_limit = true;
    } else {
      statement.limit = kDefaultKvqlScanLimit;
      statement.has_limit = false;
    }
    return statement;
  }

  Lexer lexer_;
  Token current_;
};

}  // namespace

StatusOr<KvqlStatement> ParseKvql(std::string_view input,
                                  const KvqlParserOptions& options) {
  if (input.size() > options.max_input_bytes) {
    return MakeError(
        "KVQL 输入长度超过上限（" +
        std::to_string(options.max_input_bytes) + " 字节）");
  }
  if (input.find('\0') != std::string_view::npos) {
    return MakeError("KVQL 输入不能包含 NUL 字节");
  }
  const std::size_t literal_limit =
      std::min(options.max_literal_bytes, options.max_input_bytes);
  Parser parser(input, literal_limit);
  return parser.Parse();
}

}  // namespace raftproxy
