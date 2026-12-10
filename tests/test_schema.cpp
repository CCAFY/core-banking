// db/schema.sql의 테이블로 입금과 이체를 기록할 수 있는지, 잘못된 값을 DB가 거절하는지 확인한다.
// 거래 함수가 아직 없으므로 SQL로 직접 넣는다.
#include "support/db_fixture.h"

#include <string>

class SchemaTest : public LedgerDbTest {
  protected:
    void SetUp() override
    {
        LedgerDbTest::SetUp();
        Exec("INSERT INTO account (account_no, kind) VALUES ('A', 'CUSTOMER'), ('B', 'CUSTOMER')");
    }

    // from에서 to로 amount를 옮기는 거래 한 건. entry 두 줄과 balance를 함께 바꾼다.
    void Move(const std::string &type, const std::string &from, const std::string &to,
              long long amount)
    {
        const std::string n = std::to_string(amount);
        Exec("BEGIN");
        Exec("UPDATE account SET balance = balance - " + n + " WHERE account_no = '" + from + "'");
        Exec("UPDATE account SET balance = balance + " + n + " WHERE account_no = '" + to + "'");
        Exec("WITH t AS (INSERT INTO transaction (type) VALUES ('" + type + "') RETURNING id) "
             "INSERT INTO entry (transaction_id, account_id, amount) "
             "SELECT t.id, a.id, CASE a.account_no WHEN '" + from + "' THEN -" + n + " ELSE " + n +
             " END FROM t, account a WHERE a.account_no IN ('" + from + "', '" + to + "')");
        Exec("COMMIT");
    }

    long long Balance(const std::string &no)
    {
        return QueryInt("SELECT balance FROM account WHERE account_no = '" + no + "'");
    }

    // 장부 검증: 합이 0이 아닌 거래 수 + balance가 entry 합계와 다른 계좌 수
    long long Mismatches()
    {
        return QueryInt("SELECT count(*) FROM (SELECT transaction_id FROM entry "
                        "GROUP BY transaction_id HAVING sum(amount) <> 0) t") +
               QueryInt("SELECT count(*) FROM (SELECT a.id FROM account a "
                        "LEFT JOIN entry e ON e.account_id = a.id GROUP BY a.id "
                        "HAVING a.balance <> coalesce(sum(e.amount), 0)) d");
    }
};

TEST_F(SchemaTest, DepositUsesCashAsCounterpart)
{
    Move("DEPOSIT", "CASH", "A", 10000);

    EXPECT_EQ(QueryInt("SELECT count(*) FROM entry"), 2);
    EXPECT_EQ(Balance("A"), 10000);
    EXPECT_EQ(Balance("CASH"), -10000); // 차변이 -이므로 은행 현금이 10000 늘었다는 뜻이다
    EXPECT_EQ(Mismatches(), 0);
}

TEST_F(SchemaTest, TransferMovesMoneyBetweenCustomers)
{
    Move("DEPOSIT", "CASH", "A", 10000);
    Move("TRANSFER", "A", "B", 10000);

    EXPECT_EQ(Balance("A"), 0);
    EXPECT_EQ(Balance("B"), 10000);
    EXPECT_EQ(Balance("CASH"), -10000); // 이체는 은행 현금을 바꾸지 않는다
    EXPECT_EQ(Mismatches(), 0);
}

TEST_F(SchemaTest, RejectsNegativeCustomerBalance)
{
    EXPECT_TRUE(ExecFails("UPDATE account SET balance = -1 WHERE account_no = 'A'"));
}

TEST_F(SchemaTest, RejectsInvalidEntry)
{
    Exec("INSERT INTO transaction (type) VALUES ('DEPOSIT')");

    EXPECT_TRUE(ExecFails("INSERT INTO entry (transaction_id, account_id, amount) "
                          "SELECT t.id, a.id, 0 FROM transaction t, account a "
                          "WHERE a.account_no = 'A'"));
    EXPECT_TRUE(ExecFails("INSERT INTO entry (transaction_id, account_id, amount) "
                          "SELECT id, -1, 10000 FROM transaction")); // 없는 계좌
}

// 장부 검증 조회가 한쪽만 적힌 거래를 찾아낸다. DB는 아직 이런 거래를 막지 않는다 (ADR 0004).
TEST_F(SchemaTest, CheckQueryFindsOneSidedTransaction)
{
    Exec("INSERT INTO transaction (type) VALUES ('DEPOSIT')");
    Exec("INSERT INTO entry (transaction_id, account_id, amount) "
         "SELECT t.id, a.id, 10000 FROM transaction t, account a WHERE a.account_no = 'A'");
    Exec("UPDATE account SET balance = 10000 WHERE account_no = 'A'");

    EXPECT_EQ(Mismatches(), 1);
}
