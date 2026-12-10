-- 원장 스키마 (PostgreSQL 16)
--
-- 테이블 설계는 팀이 한다.
-- 무엇을 정해야 하는지는 docs/design-questions.md의 "1. 원장 모델"을 본다.
-- 정한 내용과 이유는 docs/adr/에 기록한다.
--
-- 이 파일은 세 곳에서 그대로 실행된다.
--   1. docker compose가 DB를 처음 만들 때
--   2. scripts/db-reset.sh
--   3. 테스트가 시작할 때마다 (tests/support/db_fixture.cpp의 ResetSchema)
-- 그래서 psql 전용 명령(\로 시작하는 줄)은 쓰지 않는다.
--
-- 초안이다. 정한 이유와 아직 정하지 않은 것은 docs/adr/0004-ledger-tables.md에 있다.
--
-- amount와 balance의 부호: 대변이 +, 차변이 -다.
--   고객 예금(부채)은 늘면 +, 은행 현금(자산)은 늘면 -로 적는다.
--   그래서 한 거래에 속한 entry의 amount를 모두 더하면 0이다.

CREATE TABLE account (
    id         BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    account_no VARCHAR(20) NOT NULL UNIQUE,
    kind       VARCHAR(10) NOT NULL CHECK (kind IN ('CUSTOMER', 'BANK')),
    -- entry 합계를 미리 계산해 둔 값. 정본은 entry다 (ADR 0002)
    balance    BIGINT NOT NULL DEFAULT 0,
    -- 은행 현금 계좌는 현금이 늘수록 음수가 되므로 고객 계좌에만 건다
    CONSTRAINT account_customer_balance_not_negative CHECK (kind <> 'CUSTOMER' OR balance >= 0)
);

-- 거래 한 건
CREATE TABLE transaction (
    id         BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    type       VARCHAR(10) NOT NULL CHECK (type IN ('DEPOSIT', 'WITHDRAWAL', 'TRANSFER')),
    created_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- 거래에 속한 분개 한 줄
CREATE TABLE entry (
    id             BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    transaction_id BIGINT NOT NULL REFERENCES transaction (id),
    account_id     BIGINT NOT NULL REFERENCES account (id),
    amount         BIGINT NOT NULL CHECK (amount <> 0)
);

CREATE INDEX entry_transaction_id_idx ON entry (transaction_id);
CREATE INDEX entry_account_id_idx ON entry (account_id);

-- 은행이 가진 현금. 입금과 출금의 상대 계좌다.
INSERT INTO account (account_no, kind) VALUES ('CASH', 'BANK');
