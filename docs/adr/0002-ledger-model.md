# ADR 0002: 원장 모델 (잔액을 어디에 둘 것인가)

- 날짜: 2026-12-06
- 작성자: 김상해
- 상태: 초안

## 문제

잔액을 어디에 저장할지 정해야 한다.

잔액을 entry 테이블의 합계로만 계산하면, 잔액 10000원인 계좌에 7000원 출금 두 건이
동시에 들어올 때 두 건이 모두 통과해서 잔액이 -4000원이 된다.

원인은 두 가지다. 첫째, READ COMMITTED에서 B는 A의 커밋되지 않은 출금을 보지 못하므로
합계를 10000원으로 읽는다. 둘째, 두 출금은 같은 계좌(account_id = 1)이지만 서로 다른 새 행을
INSERT하므로 함께 Lock을 걸 행이 없고, B는 A를 기다리지 않는다.

재현 방법: 준비 단계를 한 번 실행한 뒤, psql 세션 A와 B에서 출금 SQL을 실행한다.
A가 COMMIT하기 전에 B도 INSERT까지 실행한다.

```sql
-- 준비
INSERT INTO entry (account_id, amount) VALUES (1, 10000);

-- 출금 (A, B 각각)
BEGIN;
INSERT INTO entry (account_id, amount)
SELECT 1, -7000
WHERE (SELECT sum(amount) FROM entry WHERE account_id = 1) >= 7000;
COMMIT;

-- 확인: -4000
SELECT sum(amount) FROM entry WHERE account_id = 1;
```

## 검토한 대안

1. **(가) 잔액만 저장한다.** `account` 행에 잔액 하나만 두고, 거래가 생길 때마다 그 값을 덮어쓴다.
   - 장점: 잔액 조회가 행 하나만 읽으면 끝난다. 출금은 같은 행을 조건부 UPDATE하므로
     행 Lock이 동시 출금을 한 줄로 세운다. 잔액 10000원에서 7000원 출금 두 건을 동시에 실행하면
     한 건은 기다린 뒤 `UPDATE 0`으로 거절된다(불변식 9 충족).
   - 단점: 거래 내역이 남지 않는다. 잔액이 왜 그 금액인지 증명할 수 없고, 다시 계산할 근거도 없다
     (불변식 4, 6 위반).

2. **(나) 거래 기록(entry)만 저장한다.** 잔액은 필요할 때마다 entry 합계로 계산한다.
   - 장점: 거래 내역이 모두 남는다. 잔액이 저장된 곳이 entry 하나뿐이므로 두 값이 어긋날 일이 없다.
   - 단점: 출금마다 서로 다른 새 행을 INSERT하므로 함께 Lock을 걸 행이 없다. 동시 출금이
     서로 기다리지 않고 커밋 전의 합계를 보고 모두 통과한다. `## 문제`의 재현에서 잔액이 -4000원이
     됐다(불변식 9 위반).

3. **(다) 거래 기록과 잔액을 함께 저장한다.** entry를 정본으로 두고, `account.balance`에는 entry 합계를
   미리 계산한 값을 둔다. 출금은 한 Transaction 안에서 balance를 조건부 UPDATE한 뒤 entry를 INSERT한다.
   - 장점: (가)처럼 balance 행 Lock으로 동시 출금을 막고(불변식 9), (나)처럼 거래 내역이 남는다
     (불변식 4의 전제).
   - 단점: 같은 사실이 두 곳에 있으므로 balance와 entry 합계가 어긋날 수 있다(불변식 6 위험).
     예를 들어 조건부 UPDATE가 0행인데 코드가 이를 검사하지 않고 entry를 INSERT하면,
     출금은 거절됐는데 내역에는 출금이 남는다.

## 결정

(다)를 고른다. 거래 기록(entry)과 잔액(`account.balance`)을 함께 저장한다.

- 정본은 entry다. balance는 entry 합계를 미리 계산해 둔 값이다. 둘이 다르면 entry를 기준으로
  balance를 고친다.
- 출금은 한 Transaction 안에서 balance를 조건부 UPDATE한 뒤 entry를 INSERT한다.
  UPDATE가 0행이면 entry를 INSERT하지 않고 ROLLBACK한 뒤 잔액 부족 결과 코드를 반환한다.

## 이유

원장은 거래 내역을 남기면서(불변식 4, 6) 동시에 잔액이 음수가 되지 않게(불변식 9) 해야 한다.
(가)는 내역이 없고, (나)는 동시 출금을 막을 행이 없다. 둘 다 반드시 지켜야 하는 불변식을
구조적으로 깨며, 장치를 덧붙여도 고칠 수 없다.

(다)도 대가가 있다. balance와 entry 합계가 어긋날 수 있다(불변식 6 위험). 하지만 이 위험은
막을 장치가 있다. 같은 Transaction이 중간 실패로 한쪽만 반영되는 것을 막고(Atomicity),
주기적인 대사가 코드 버그나 수동 수정으로 생긴 어긋남을 찾아낸다.

즉 (가)와 (나)는 불변식을 깨고, (다)는 불변식을 위험하게 만들지만 그 위험은 관리할 수 있다.
이 판단의 근거는 `## 문제`의 재현(잔액 -4000원)과, balance 행을 조건부 UPDATE했을 때
두 번째 출금이 기다린 뒤 `UPDATE 0`으로 거절된 실험이다.

## 증명

`tests/test_adr0002_balance.cpp`. 테스트가 세션 두 개를 libpq로 직접 열고 SQL 실행 순서를 정해서
동시 출금을 재현한다. 원장 테이블 설계가 아직 없으므로 결정에 필요한 최소 테이블을 테스트 안에서 만든다.

| 테스트 | 확인하는 것 | 결과 |
|---|---|---|
| `EntryOnlyLetsConcurrentWithdrawalsOverdraw` | balance 행을 빼면 B가 기다리지 않고 통과해 entry 합계가 -4000이 된다 | 통과 |
| `BalanceRowSerializesAndRejectsSecondWithdrawal` | balance 행이 있으면 B가 행 Lock을 기다리고 `UPDATE 0`으로 거절된다. balance와 entry 합계가 모두 3000이다 | 통과 |
| `ReconciliationFindsBalanceThatDisagreesWithEntries` | `UPDATE 0`을 확인하지 않는 버그가 있으면 둘이 어긋나고, 대사 조회가 그 계좌를 찾는다 | 통과 |

실행 환경: 2026-12-06, `docker compose run --rm dev scripts/test.sh`, PostgreSQL 16.16, READ COMMITTED.

## 남은 한계

- **어긋남은 사후에만 찾는다.** 대사는 balance와 entry 합계가 어긋난 것을 찾아낼 뿐 막지는 못한다.
  대사와 대사 사이에는 틀린 balance로 출금 가능 여부를 판단할 수 있다. 대사 주기와 어긋남을
  찾았을 때의 처리 절차는 아직 정하지 않았다.
- **entry 삭제와 수정은 이 결정으로 막지 못한다(불변식 4).** (다)는 거래 내역이 남게 할 뿐이다.
  `UPDATE`·`DELETE FROM entry`를 막는 장치(예: 권한 회수, 트리거)는 ADR 0002의 다른 결정 항목에서 정한다.
- **한 계좌에 출금이 몰리면 줄을 선다.** 같은 balance 행에 Lock을 걸기 때문이다. 한 계좌에
  10개 연결로 출금을 몰아넣었을 때 조건부 UPDATE 방식은 평균 2,881 tps였다(2026-11-29 측정,
  `pgbench -c 10 -j 4 -T 12`). 현재 규모에서는 문제가 되지 않지만, 요청이 한 계좌에 몰리는 경우는
  나중에 다시 봐야 한다.
