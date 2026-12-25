-- The tables of the history, see doc/history_design.md, section 4.
--
--     mysql <database> < schema.sql

CREATE TABLE order_history (
    user_id       INT UNSIGNED     NOT NULL,
    order_id      BIGINT UNSIGNED  NOT NULL,
    market_id     INT UNSIGNED     NOT NULL,
    type          TINYINT UNSIGNED NOT NULL,   -- 1 limit, 2 market
    side          TINYINT UNSIGNED NOT NULL,   -- 1 ask, 2 bid
    finish        TINYINT UNSIGNED NOT NULL,   -- 1 filled, 2 cancelled, 3 a market order's rest returned
    create_time   BIGINT UNSIGNED  NOT NULL,   -- microseconds, UTC
    finish_time   BIGINT UNSIGNED  NOT NULL,
    price         DECIMAL(38,18)   NOT NULL,
    amount        DECIMAL(38,18)   NOT NULL,
    filled_stock  DECIMAL(38,18)   NOT NULL,
    filled_money  DECIMAL(38,18)   NOT NULL,
    money_fee     DECIMAL(38,18)   NOT NULL,
    stock_fee     DECIMAL(38,18)   NOT NULL,
    source        VARCHAR(31)      NOT NULL,   -- SOURCE_MAX_LEN of the engine
    PRIMARY KEY (user_id, order_id),
    KEY idx_user_market (user_id, market_id, order_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin
  PARTITION BY HASH (user_id) PARTITIONS 100;

CREATE TABLE trade_history (
    user_id        INT UNSIGNED     NOT NULL,
    trade_id       BIGINT UNSIGNED  NOT NULL,
    side           TINYINT UNSIGNED NOT NULL,  -- 1 ask, 2 bid: the two rows of a user trading with itself
    market_id      INT UNSIGNED     NOT NULL,
    order_id       BIGINT UNSIGNED  NOT NULL,
    role           TINYINT UNSIGNED NOT NULL,  -- 1 maker, 2 taker
    time           BIGINT UNSIGNED  NOT NULL,
    price          DECIMAL(38,18)   NOT NULL,
    amount         DECIMAL(38,18)   NOT NULL,
    money          DECIMAL(38,18)   NOT NULL,
    fee            DECIMAL(38,18)   NOT NULL,
    fee_asset_id   INT UNSIGNED     NOT NULL,
    other_user_id  INT UNSIGNED     NOT NULL,  -- the other side, not shown to users
    other_order_id BIGINT UNSIGNED  NOT NULL,
    PRIMARY KEY (user_id, trade_id, side),
    KEY idx_user_market (user_id, market_id, trade_id),
    KEY idx_user_order  (user_id, order_id, trade_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin
  PARTITION BY HASH (user_id) PARTITIONS 100;

CREATE TABLE balance_history (
    user_id     INT UNSIGNED     NOT NULL,
    balance_id  BIGINT UNSIGNED  NOT NULL,     -- from the engine
    asset_id    INT UNSIGNED     NOT NULL,
    business    VARCHAR(31)      NOT NULL,     -- BUSINESS_NAME_MAX_LEN of the engine
    business_id BIGINT UNSIGNED  NOT NULL,     -- of asset.update, or the trade id
    time        BIGINT UNSIGNED  NOT NULL,
    `change`    DECIMAL(38,18)   NOT NULL,
    balance     DECIMAL(38,18)   NOT NULL,     -- the total after the change, available + frozen
    detail      VARCHAR(4096)    NOT NULL,     -- JSON, at most 4096 bytes in the engine; '' for none
    PRIMARY KEY (user_id, balance_id),
    KEY idx_user_asset    (user_id, asset_id, balance_id),
    KEY idx_user_business (user_id, business, balance_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin
  PARTITION BY HASH (user_id) PARTITIONS 100;

-- From a time to an id: one id that was given in that minute, any of them.
CREATE TABLE id_by_minute (
    kind      TINYINT UNSIGNED NOT NULL,       -- 1 order, 2 trade, 3 balance (ID_KIND_xxx)
    minute    INT UNSIGNED     NOT NULL,       -- minutes since the epoch, UTC
    id        BIGINT UNSIGNED  NOT NULL,
    PRIMARY KEY (kind, minute)
) ENGINE=InnoDB;
