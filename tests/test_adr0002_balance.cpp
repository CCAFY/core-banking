// ADR 0002 결정 1(잔액을 어디에 둘 것인가)의 증명 테스트.
//
// 세션 두 개(A, B)를 libpq로 직접 열고, 문장 실행 순서를 테스트가 정해서 동시 출금을 재현한다.
// 원장 테이블 설계는 아직 정해지지 않았으므로, 이 파일은 결정에 필요한 최소 테이블을
// 테스트 안에서 직접 만든다. 실제 스키마가 생기면 그 스키마로 옮긴다.
#include "support/db_fixture.h"

#include <libpq-fe.h>

#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>

namespace {

std::string EnvOr(const char *name, const char *fallback)
{
    const char *value = std::getenv(name);
    return (value != nullptr && value[0] != '\0') ? value : fallback;
}

std::string ConnInfo()
{
    return "host=" + EnvOr("LEDGER_DB_HOST", "localhost") +
           " port=" + EnvOr("LEDGER_DB_PORT", "5432") +
           " dbname=" + EnvOr("LEDGER_DB_NAME", "ledger") +
           " user=" + EnvOr("LEDGER_DB_USER", "ledger") +
           " password=" + EnvOr("LEDGER_DB_PASSWORD", "ledger") +
           " options='-c client_min_messages=warning'";
}

// 출금 SQL. 잔액이 7000 이상일 때만 7000을 뺀다.
const char *kEntryOnlyWithdraw =
    "INSERT INTO entry (account_id, amount) "
    "SELECT 1, -7000 "
    "WHERE (SELECT sum(amount) FROM entry WHERE account_id = 1) >= 7000";

const char *kBalanceWithdraw =
    "UPDATE account SET balance = balance - 7000 WHERE id = 1 AND balance >= 7000";

const char *kWithdrawEntry = "INSERT INTO entry (account_id, amount) VALUES (1, -7000)";

// 테스트가 직접 조종하는 DB 세션 하나.
class Session {
  public:
    Session() : conn_(PQconnectdb(ConnInfo().c_str())) {}
    ~Session() { PQfinish(conn_); }
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    bool Ok() const { return PQstatus(conn_) == CONNECTION_OK; }
    int Pid() const { return PQbackendPID(conn_); }

    // 실행하고, 바뀐 행 수를 돌려준다. 실패하면 -1.
    int Run(const char *sql)
    {
        PGresult *res = PQexec(conn_, sql);
        int rows = ResultRows(res);
        PQclear(res);
        return rows;
    }

    // 결과를 기다리지 않고 보낸다. 결과는 Wait()로 받는다.
    bool Send(const char *sql) { return PQsendQuery(conn_, sql) == 1; }

    // Send()로 보낸 문장이 끝날 때까지 기다리고, 바뀐 행 수를 돌려준다.
    int Wait()
    {
        int rows = -1;
        PGresult *res = nullptr;
        while ((res = PQgetResult(conn_)) != nullptr) {
            rows = ResultRows(res);
            PQclear(res);
        }
        return rows;
    }

  private:
    static int ResultRows(PGresult *res)
    {
        if (PQresultStatus(res) != PGRES_COMMAND_OK) {
            return -1;
        }
        const char *n = PQcmdTuples(res);
        return (n[0] == '\0') ? 0 : std::atoi(n);
    }

    PGconn *conn_;
};

} // namespace

class Adr0002BalanceTest : public LedgerDbTest {
  protected:
    void SetUp() override
    {
        LedgerDbTest::SetUp();
        Exec("CREATE TABLE entry (id BIGSERIAL PRIMARY KEY, account_id BIGINT NOT NULL, "
             "amount BIGINT NOT NULL)");
        Exec("CREATE TABLE account (id BIGINT PRIMARY KEY, balance BIGINT NOT NULL)");
        Exec("INSERT INTO entry (account_id, amount) VALUES (1, 10000)");
        Exec("INSERT INTO account (id, balance) VALUES (1, 10000)");
    }

    // pid 세션이 행 Lock을 기다리는 중인지 최대 5초 동안 확인한다.
    bool WaitsForLock(int pid)
    {
        const std::string sql = "SELECT count(*) FROM pg_stat_activity "
                                "WHERE wait_event_type = 'Lock' AND pid = " +
                                std::to_string(pid);
        for (int i = 0; i < 100; i++) {
            if (QueryInt(sql) == 1) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return false;
    }

    long long EntrySum() { return QueryInt("SELECT sum(amount) FROM entry WHERE account_id = 1"); }
    long long Balance() { return QueryInt("SELECT balance FROM account WHERE id = 1"); }
};

// (나) entry만 있을 때: 잠글 행이 없으므로 두 출금이 모두 통과해 잔액이 음수가 된다.
// 결정한 장치(balance 행)를 뺀 경우다. 불변식 9가 깨지는 것을 확인한다.
TEST_F(Adr0002BalanceTest, EntryOnlyLetsConcurrentWithdrawalsOverdraw)
{
    Session a;
    Session b;
    ASSERT_TRUE(a.Ok() && b.Ok());
    // B가 Lock을 기다리게 되면 무한정 멈추지 않고 실패하도록 한다.
    ASSERT_EQ(b.Run("SET statement_timeout = 2000"), 0);

    ASSERT_EQ(a.Run("BEGIN"), 0);
    ASSERT_EQ(a.Run(kEntryOnlyWithdraw), 1); // A: 합계 10000을 보고 통과

    ASSERT_EQ(b.Run("BEGIN"), 0);
    // B: A의 출금은 커밋 전이라 보이지 않는다. 합계 10000을 보고 기다리지 않고 통과한다.
    EXPECT_EQ(b.Run(kEntryOnlyWithdraw), 1);

    ASSERT_EQ(a.Run("COMMIT"), 0);
    ASSERT_EQ(b.Run("COMMIT"), 0);

    EXPECT_EQ(EntrySum(), -4000);
}

// (다) entry + balance: balance 행을 조건부 UPDATE하면 B는 A의 행 Lock을 기다리고,
// A가 커밋한 뒤 최신 잔액(3000)으로 조건을 다시 검사해 0행이 된다. B는 ROLLBACK한다.
// 불변식 9(음수 금지)와 6(잔액 = 거래 기록 합계)이 함께 지켜지는 것을 확인한다.
TEST_F(Adr0002BalanceTest, BalanceRowSerializesAndRejectsSecondWithdrawal)
{
    Session a;
    Session b;
    ASSERT_TRUE(a.Ok() && b.Ok());

    ASSERT_EQ(a.Run("BEGIN"), 0);
    ASSERT_EQ(a.Run(kBalanceWithdraw), 1); // A: balance 행 Lock 획득, 10000 -> 3000

    ASSERT_EQ(b.Run("BEGIN"), 0);
    ASSERT_TRUE(b.Send(kBalanceWithdraw));
    EXPECT_TRUE(WaitsForLock(b.Pid())); // B: 같은 행이므로 기다린다

    ASSERT_EQ(a.Run(kWithdrawEntry), 1);
    ASSERT_EQ(a.Run("COMMIT"), 0); // A 커밋 -> Lock 해제

    EXPECT_EQ(b.Wait(), 0); // B: 3000 >= 7000이 거짓이므로 0행
    ASSERT_EQ(b.Run("ROLLBACK"), 0); // 0행이면 entry를 남기지 않고 끝낸다

    EXPECT_EQ(Balance(), 3000);
    EXPECT_EQ(EntrySum(), 3000);
    EXPECT_EQ(QueryInt("SELECT count(*) FROM entry WHERE amount < 0"), 1);
}

// (다)의 대가: UPDATE가 0행인데 코드가 확인하지 않고 entry를 남기면 balance와 entry 합계가
// 어긋난다(불변식 6). Transaction은 이것을 막지 못하고, 대사 조회가 찾아낸다.
TEST_F(Adr0002BalanceTest, ReconciliationFindsBalanceThatDisagreesWithEntries)
{
    Exec("UPDATE account SET balance = 3000 WHERE id = 1");
    Exec("INSERT INTO entry (account_id, amount) VALUES (1, -7000)");

    Session b;
    ASSERT_TRUE(b.Ok());
    ASSERT_EQ(b.Run("BEGIN"), 0);
    ASSERT_EQ(b.Run(kBalanceWithdraw), 0);  // 잔액 부족
    ASSERT_EQ(b.Run(kWithdrawEntry), 1);    // 버그: 0행을 확인하지 않고 기록을 남긴다
    ASSERT_EQ(b.Run("COMMIT"), 0);          // 두 문장 모두 성공했으므로 커밋된다

    EXPECT_EQ(Balance(), 3000);
    EXPECT_EQ(EntrySum(), -4000);

    // 대사: 잔액과 거래 기록 합계가 다른 계좌의 수
    EXPECT_EQ(QueryInt("SELECT count(*) FROM ("
                       "  SELECT a.id FROM account a LEFT JOIN entry e ON e.account_id = a.id"
                       "  GROUP BY a.id, a.balance"
                       "  HAVING a.balance <> coalesce(sum(e.amount), 0)) AS diff"),
              1);
}
