#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <variant>

#include "trading_common/types.h"

namespace trading {

// 订单被拒绝的统一原因编码，供风控、OMS 和客户端回执共同使用。
enum class RejectReason : std::uint8_t {
  kNone = 0,               // 未被拒绝
  kInvalidOrder = 1,       // 订单字段非法或数量不为正
  kPriceOutsideLimit = 2,  // 委托价超出当日涨跌停范围
  kInsufficientFunds = 3,  // 可用资金不足
  kInsufficientPosition = 4,  // 可用持仓不足
  kRateLimited = 5,           // 超过账户或标的流控限制
  kSelfTrade = 6,             // 违反自成交限制
  kSystemUnavailable = 7,     // 风控或依赖服务当前不可用
};

// 行情帧类型，用于区分快照边界、逐档更新和成交回报。
enum class MarketFeedFrameType : std::uint8_t {
  kSnapshotBegin = 0,   // 开始传输指定快照
  kL2LevelUpdate = 1,   // 更新一个买卖档位
  kSnapshotEnd = 2,     // 指定快照传输完成
  kTrade = 3,           // 一笔撮合成交
};

// 删除标志，表示 L2LevelUpdate 应移除对应价位。
inline constexpr std::uint8_t kMarketFeedFlagDelete = 0x01;
// 快照标志，表示该帧属于快照边界或快照内更新。
inline constexpr std::uint8_t kMarketFeedFlagSnapshot = 0x02;

// 从外部入口进入 OMS 的新单或撤单请求。
struct alignas(64) OrderCommand {
  std::uint64_t req_id{0};  // 请求唯一标识，用于异步风控结果关联
  CmdType cmd_type{CmdType::kNewOrder};        // 新单或撤单命令
  Side side{Side::kBuy};                      // 买卖方向
  OrderType order_type{OrderType::kLimit};    // 限价、市价、IOC 或 FOK
  SymbolId symbol_id{0};                      // 交易标的标识
  OrderId order_id{0};  // OMS 分配的新单号；撤单时指出目标订单
  AccountId account_id{0};  // 下单账户
  Price price{0};           // 限价委托价；市价单固定为 0
  Qty qty{0};               // 委托数量，必须为正数
  std::uint64_t timestamp_ns{0};  // 请求创建时间，单位纳秒
  TraceAndOrderMeta meta{};        // 全链路定序和阶段时间戳
};

// OmsLedger 在接单时固化的 maker/taker 手续费率。
struct OrderFeeTerms {
  std::uint32_t maker_fee_rate_ppm{0};
  std::uint32_t taker_fee_rate_ppm{0};

  bool operator==(const OrderFeeTerms&) const = default;

  bool IsValid() const noexcept {
    return maker_fee_rate_ppm <= 1'000'000 &&
           taker_fee_rate_ppm <= 1'000'000;
  }

  // 订单角色未定时供预冻结使用保守费率。
  std::uint32_t ConservativeFeeRatePpm() const noexcept {
    return maker_fee_rate_ppm > taker_fee_rate_ppm
               ? maker_fee_rate_ppm
               : taker_fee_rate_ppm;
  }
};

// OmsLedger 发往 RiskGate 的订单请求，费用条款在下单时固定。
struct alignas(8) RiskOrderRequest {
  OrderCommand command{};
  OrderFeeTerms fee_terms{};
};

// RiskGate 返回的异步风控结果，包含 OMS 落账所需的冻结金额和数量。
struct alignas(8) RiskDecision {
  std::uint64_t req_id{0};  // 对应 OrderCommand 的请求标识
  OrderId order_id{0};      // 被审核的新单号或撤单目标订单号
  AccountId account_id{0};  // 被审核账户
  Price risk_price{0};  // 风控校验及买单冻结使用的保守价格
  Qty approved_qty{0};  // 风控允许继续处理的数量
  Price frozen_amount{0};  // 买单应新增冻结的资金
  CmdType cmd_type{CmdType::kNewOrder};  // 被审核命令类型
  bool approved{false};                  // 是否通过风控
  RejectReason reject_reason{RejectReason::kNone};  // 拒绝时的具体原因
  std::array<std::uint8_t, 5> reserved{};  // 对齐及后续扩展保留，必须置零
};

// 一笔双边成交；maker/taker 身份及买卖双方由 aggressor_side 唯一确定。
struct alignas(64) TradeEvent {
  TradeId trade_id{0};  // 全局唯一成交编号
  SymbolId symbol_id{0};  // 成交标的
  Side aggressor_side{Side::kBuy};  // 主动方方向
  Price exec_price{0};              // 实际成交价
  Qty exec_qty{0};                  // 本次成交数量
  OrderId maker_order_id{0};        // 被动方订单号
  AccountId maker_account_id{0};    // 被动方账户
  Qty maker_leaves_qty{0};          // 被动方成交后的剩余未成交量
  OrderId taker_order_id{0};        // 主动方订单号
  AccountId taker_account_id{0};    // 主动方账户
  Qty taker_leaves_qty{0};          // 主动方成交后的剩余未成交量
  std::uint64_t timestamp_ns{0};    // 撮合时间，单位纳秒
  TraceAndOrderMeta meta{};         // 全链路定序和阶段时间戳

  // 主动买时 taker 为买方，否则 maker 为买方。
  constexpr AccountId BuyerAccountId() const {
    return aggressor_side == Side::kBuy ? taker_account_id : maker_account_id;
  }
  // 主动买时 maker 为卖方，否则 taker 为卖方。
  constexpr AccountId SellerAccountId() const {
    return aggressor_side == Side::kBuy ? maker_account_id : taker_account_id;
  }
  // 返回买方对应的订单号。
  constexpr OrderId BuyerOrderId() const {
    return aggressor_side == Side::kBuy ? taker_order_id : maker_order_id;
  }
  // 返回卖方对应的订单号。
  constexpr OrderId SellerOrderId() const {
    return aggressor_side == Side::kBuy ? maker_order_id : taker_order_id;
  }
};

// 新单已被 OMS 接收并分配订单号后的确认事件。
struct alignas(64) OrderAckEvent {
  std::uint64_t req_id{0};  // 原始请求标识
  OrderId order_id{0};      // OMS 分配的订单号
  AccountId account_id{0};  // 下单账户
  SymbolId symbol_id{0};    // 交易标的
  Side side{Side::kBuy};    // 买卖方向
  OrderType order_type{OrderType::kLimit};  // 订单类型
  std::array<std::uint8_t, 2> reserved{};  // 对齐保留，必须置零
  Price price{0};              // 委托价格
  Qty qty{0};                  // 委托数量
  std::uint64_t timestamp_ns{0};  // 确认时间，单位纳秒
  TraceAndOrderMeta meta{};       // 全链路定序和阶段时间戳
};

// 撤单完成事件，表示指定订单的剩余数量已不再参与撮合。
struct alignas(64) OrderCanceledEvent {
  std::uint64_t req_id{0};  // 撤单请求标识
  OrderId order_id{0};      // 被撤销的订单号
  AccountId account_id{0};  // 订单所属账户
  SymbolId symbol_id{0};    // 交易标的
  Side side{Side::kBuy};    // 原订单方向
  std::array<std::uint8_t, 3> reserved{};  // 对齐保留，必须置零
  Qty canceled_qty{0};  // 撤销时的剩余未成交数量
  std::uint64_t timestamp_ns{0};  // 撤单完成时间，单位纳秒
  TraceAndOrderMeta meta{};       // 全链路定序和阶段时间戳
};

// 订单被拒绝事件，携带原请求标识和可对外解释的拒绝原因。
struct alignas(64) OrderRejectedEvent {
  std::uint64_t req_id{0};  // 被拒请求标识
  OrderId order_id{0};      // 关联订单号；尚未分配时为 0
  AccountId account_id{0};  // 请求账户
  SymbolId symbol_id{0};    // 交易标的
  Side side{Side::kBuy};    // 请求方向
  RejectReason reason{RejectReason::kNone};  // 具体拒绝原因
  CmdType cmd_type{CmdType::kNewOrder};      // 被拒命令类型
  std::uint8_t reserved{0};                  // 对齐保留，必须置零
  Price price{0};              // 原委托价格
  Qty qty{0};                  // 原委托数量
  std::uint64_t timestamp_ns{0};  // 拒绝时间，单位纳秒
  TraceAndOrderMeta meta{};       // 全链路定序和阶段时间戳
};

// L2 单档聚合变化；数量归零表示删除该价位。
struct alignas(8) L2LevelDelta {
  SymbolId symbol_id{0};             // 交易标的
  Side side{Side::kBuy};             // 买卖方向
  std::array<std::uint8_t, 3> reserved{};  // 对齐保留，必须置零
  Price price{0};                    // 档位价格
  Qty new_total_qty{0};              // 变化后的档位总量
  std::uint32_t new_order_count{0};  // 变化后的订单数量
  std::array<std::uint8_t, 4> reserved_tail{};  // 尾部保留，必须置零
};

// 订单处理链路统一事件容器，便于回传通道传递不同结果类型。
using MatchEvent =
    std::variant<OrderAckEvent, TradeEvent, OrderCanceledEvent,
                 OrderRejectedEvent>;

// 行情帧用于快照同步、L2 逐档更新和成交广播。
struct alignas(64) MarketFeedFrame {
  SeqNum feed_seq_num{0};  // 连续行情序号，用于检测丢帧
  std::uint64_t timestamp_ns{0};  // 行情生成时间，单位纳秒
  Price price{0};  // L2 档位价格或成交价格
  Qty qty{0};  // L2 档位总量或本次成交量；删除帧为 0
  std::uint64_t snapshot_id{0};  // 所属盘口快照编号
  SymbolId symbol_id{0};         // 交易标的
  MarketFeedFrameType frame_type{
      MarketFeedFrameType::kL2LevelUpdate};  // 当前帧语义
  Side side{Side::kBuy};  // 档位方向；成交帧表示主动方方向
  std::uint8_t flags{0};  // kMarketFeedFlagDelete 等标志位
  std::uint8_t reserved{0};  // 对齐及后续扩展保留，必须置零
  TraceAndOrderMeta meta{};  // 全链路定序和阶段时间戳
};

// 交易时段迁移事件，供撮合、回放和外部状态消费者共同订阅。
struct alignas(64) SessionTransitionEvent {
  std::uint64_t timestamp_ns{0};  // 迁移生效时间，单位纳秒
  SessionPhase previous_phase{SessionPhase::kPreOpen};  // 迁移前时段
  SessionPhase next_phase{SessionPhase::kPreOpen};      // 迁移后时段
  std::array<std::uint8_t, 6> reserved{};  // 对齐保留，必须置零
  TraceAndOrderMeta meta{};  // 全链路定序和阶段扩展字段
};

static_assert(std::is_standard_layout_v<OrderCommand>);
static_assert(std::is_trivially_copyable_v<OrderCommand>);
static_assert(sizeof(OrderCommand) == 128);
static_assert(alignof(OrderCommand) == 64);
static_assert(offsetof(OrderCommand, symbol_id) == 12);
static_assert(offsetof(OrderCommand, order_id) == 16);
static_assert(offsetof(OrderCommand, timestamp_ns) == 48);
static_assert(offsetof(OrderCommand, meta) == 64);

static_assert(std::is_standard_layout_v<OrderFeeTerms>);
static_assert(std::is_trivially_copyable_v<OrderFeeTerms>);
static_assert(sizeof(OrderFeeTerms) == 8);
static_assert(std::is_standard_layout_v<RiskOrderRequest>);
static_assert(std::is_trivially_copyable_v<RiskOrderRequest>);
static_assert(sizeof(RiskOrderRequest) == 192);
static_assert(alignof(RiskOrderRequest) == 64);

static_assert(std::is_standard_layout_v<RiskDecision>);
static_assert(std::is_trivially_copyable_v<RiskDecision>);
static_assert(sizeof(RiskDecision) == 56);
static_assert(alignof(RiskDecision) == 8);

static_assert(std::is_standard_layout_v<TradeEvent>);
static_assert(std::is_trivially_copyable_v<TradeEvent>);
static_assert(sizeof(TradeEvent) == 192);
static_assert(alignof(TradeEvent) == 64);
static_assert(offsetof(TradeEvent, exec_price) == 16);
static_assert(offsetof(TradeEvent, timestamp_ns) == 80);
static_assert(offsetof(TradeEvent, meta) == 128);

static_assert(std::is_trivially_copyable_v<OrderAckEvent>);
static_assert(sizeof(OrderAckEvent) == 128);
static_assert(alignof(OrderAckEvent) == 64);
static_assert(offsetof(OrderAckEvent, meta) == 64);
static_assert(std::is_trivially_copyable_v<OrderCanceledEvent>);
static_assert(sizeof(OrderCanceledEvent) == 128);
static_assert(alignof(OrderCanceledEvent) == 64);
static_assert(offsetof(OrderCanceledEvent, meta) == 64);
static_assert(std::is_trivially_copyable_v<OrderRejectedEvent>);
static_assert(sizeof(OrderRejectedEvent) == 128);
static_assert(alignof(OrderRejectedEvent) == 64);
static_assert(offsetof(OrderRejectedEvent, meta) == 64);

static_assert(std::is_standard_layout_v<L2LevelDelta>);
static_assert(std::is_trivially_copyable_v<L2LevelDelta>);
static_assert(sizeof(L2LevelDelta) == 32);
static_assert(alignof(L2LevelDelta) == 8);
static_assert(offsetof(L2LevelDelta, price) == 8);
static_assert(offsetof(L2LevelDelta, new_total_qty) == 16);
static_assert(offsetof(L2LevelDelta, new_order_count) == 24);

static_assert(std::is_standard_layout_v<MarketFeedFrame>);
static_assert(std::is_trivially_copyable_v<MarketFeedFrame>);
static_assert(sizeof(MarketFeedFrame) == 128);
static_assert(alignof(MarketFeedFrame) == 64);
static_assert(offsetof(MarketFeedFrame, price) == 16);
static_assert(offsetof(MarketFeedFrame, symbol_id) == 40);
static_assert(offsetof(MarketFeedFrame, frame_type) == 44);
static_assert(offsetof(MarketFeedFrame, reserved) == 47);
static_assert(offsetof(MarketFeedFrame, meta) == 64);

static_assert(std::is_standard_layout_v<SessionTransitionEvent>);
static_assert(std::is_trivially_copyable_v<SessionTransitionEvent>);
static_assert(sizeof(SessionTransitionEvent) == 128);
static_assert(alignof(SessionTransitionEvent) == 64);
static_assert(offsetof(SessionTransitionEvent, timestamp_ns) == 0);
static_assert(offsetof(SessionTransitionEvent, previous_phase) == 8);
static_assert(offsetof(SessionTransitionEvent, next_phase) == 9);
static_assert(offsetof(SessionTransitionEvent, meta) == 64);

static_assert(std::variant_size_v<MatchEvent> == 4);
static_assert(std::is_trivially_copyable_v<MatchEvent>);
static_assert(sizeof(MatchEvent) == 256);
static_assert(alignof(MatchEvent) == 64);

}  // namespace trading
