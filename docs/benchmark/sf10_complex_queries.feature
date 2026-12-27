#encoding: utf-8
# 测试目标: LDBC SF10 量级下多跳与变长路径等复杂查询
# 前提: SF10 数据已预加载，通过 Given an already exist graph 切换到 sf10 数据库
# 起点 Person: id=8599 (German, degree=1455) 作为多数场景的锚点
#
# 分组:
#   一、定长多跳 (Scenario 1-6)
#   二、变长路径 (Scenario 7-13)
#   三、聚合运算与分组 (Scenario 14-19)
#   四、排序与分页 (Scenario 20-25)
#   五、复杂路径模式 (Scenario 26-33)
#   六、边界与空结果 (Scenario 34-40)

Feature: SF10 多跳与变长路径复杂查询

  # ============================================================
  # 一、定长多跳
  # ============================================================

  Scenario: [1] 2-hop Person→KNOWS→Person→LIKES→Comment (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS]->(p2:Person)-[:LIKES]->(c:Comment)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt    |
      | 693882 |

  Scenario: [2] 2-hop Person→KNOWS→Person→HAS_CREATOR→Post (起点 id=8599, 空结果)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS]->(p2:Person)-[:HAS_CREATOR]->(po:Post)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt |
      | 0   |

  Scenario: [3] 3-hop Person→KNOWS→Person→KNOWS→Person→LIKES→Comment (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS]->(p2:Person)-[:KNOWS]->(p3:Person)-[:LIKES]->(c:Comment)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt      |
      | 57482591 |

  Scenario: [4] 2-hop friends of friends 具体节点 (起点 id=8599, LIMIT 20)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS]->(p2:Person)-[:KNOWS]->(p3:Person)
      RETURN p3.id AS friendOfFriendId, p3.firstName AS firstName, p3.lastName AS lastName
      ORDER BY p3.id
      LIMIT 20
      """
    Then the result should be, in order:
      | friendOfFriendId | firstName        | lastName  |
      | 9496             | 'Anton'          | 'Dube'    |
      | 9995             | 'Meera'          | 'Singh'   |
      | 10237            | 'Ivan'           | 'Efimkin' |
      | 11510            | 'Bernard'        | 'Ako'     |
      | 13177            | 'Denis'          | 'Hunter'  |
      | 16411            | 'Brian'          | 'Jones'   |
      | 16514            | 'Faisal Ahmad'   | 'Khan'    |
      | 16885            | 'Mike'           | 'Davis'   |
      | 17158            | 'Dan'            | 'Li'      |
      | 18103            | 'Muhammad'       | 'Budjana' |
      | 18283            | 'Javier'         | 'Castillo'|
      | 18476            | 'Barbara'        | 'Kanam'   |
      | 18639            | 'Gabriel'        | 'Gonzalez'|
      | 19041            | 'Hsin'           | 'Huang'   |
      | 20279            | 'Bob'            | 'Williams'|
      | 20305            | 'Jim'            | 'Smith'   |
      | 20305            | 'Jim'            | 'Smith'   |
      | 21125            | 'James'          | 'Baldini' |
      | 21914            | 'Hideki'         | 'Tanaka'  |
      | 22154            | 'Erik'           | 'Andresen'|

  Scenario: [5] 2-hop 异构 Person→KNOWS→Person→WORK_AT→Org←STUDY_AT←Person (起点 id=8599, 空结果)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS]->(p2:Person)-[:WORK_AT]->(org:Organisation)<-[:STUDY_AT]-(p3:Person)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt |
      | 0   |

  Scenario: [6] Post→HAS_CREATOR→Person 反查 Post 数 Top-10
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (po:Post)-[:HAS_CREATOR]->(p:Person)
      WITH p, count(po) AS postCount
      RETURN p.id AS personId, p.firstName AS name, postCount
      ORDER BY postCount DESC
      LIMIT 10
      """
    Then the result should be, in order:
      | personId       | name            | postCount |
      | 2199023262543  | 'Samir'         | 3021      |
      | 38953          | 'Balbhadra'     | 2776      |
      | 4398046522911  | 'Jose'          | 2380      |
      | 6597069780295  | 'Djibril Diop'  | 2133      |
      | 29011          | 'Jie'           | 2104      |
      | 4398046574506  | 'Ahmad'         | 2075      |
      | 6597069807243  | 'Ilias'         | 1964      |
      | 4398046565439  | 'Vinod'         | 1931      |
      | 2199023269673  | 'Binh'          | 1916      |
      | 22140          | 'Aamir'         | 1902      |

  # ============================================================
  # 二、变长路径
  # ============================================================

  Scenario: [7] [:KNOWS*1..3] 每层去重人数 (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH path = (p1:Person {id: 8599})-[:KNOWS*1..3]->(p2:Person)
      WITH length(path) AS hops, count(DISTINCT p2) AS reachableCount
      RETURN hops, reachableCount
      ORDER BY hops
      """
    Then the result should be, in order:
      | hops | reachableCount |
      | 1    | 1455           |
      | 2    | 28528          |
      | 3    | 55035          |

  Scenario: [8] [:KNOWS*2..4] 去重可达人数 (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS*2..4]->(p2:Person)
      RETURN count(DISTINCT p2) AS reachableCount
      """
    Then the result should be, in any order:
      | reachableCount |
      | 56810          |


  Scenario: [10] shortestPath 两人最短路径
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (a:Person {id: 8599}), (b:Person {id: 2783})
      MATCH path = shortestPath((a)-[:KNOWS*]-(b))
      RETURN length(path) AS shortestHops
      """
    Then the result should be, in any order:
      | shortestHops |
      | 2            |

  Scenario: [11] 变长 hops>1 结果采样 (起点 id=8599, LIMIT 20)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH path = (p1:Person {id: 8599})-[:KNOWS*1..3]->(p2:Person)
      WHERE length(path) > 1
      RETURN p2.id AS reachableId, p2.firstName AS name, length(path) AS hops
      ORDER BY hops, reachableId
      LIMIT 20
      """
    Then the result should be, in order:
      | reachableId | name             | hops |
      | 9496        | 'Anton'          | 2    |
      | 9995        | 'Meera'          | 2    |
      | 10237       | 'Ivan'           | 2    |
      | 11510       | 'Bernard'        | 2    |
      | 13177       | 'Denis'          | 2    |
      | 16411       | 'Brian'          | 2    |
      | 16514       | 'Faisal Ahmad'   | 2    |
      | 16885       | 'Mike'           | 2    |
      | 17158       | 'Dan'            | 2    |
      | 18103       | 'Muhammad'       | 2    |
      | 18283       | 'Javier'         | 2    |
      | 18476       | 'Barbara'        | 2    |
      | 18639       | 'Gabriel'        | 2    |
      | 19041       | 'Hsin'           | 2    |
      | 20279       | 'Bob'            | 2    |
      | 20305       | 'Jim'            | 2    |
      | 20305       | 'Jim'            | 2    |
      | 21125       | 'James'          | 2    |
      | 21914       | 'Hideki'         | 2    |
      | 22154       | 'Erik'           | 2    |

  Scenario: [12] 双向变长 Undirected KNOWS*1..3 去重可达 (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH path = (p1:Person {id: 8599})-[:KNOWS*1..3]-(p2:Person)
      RETURN count(DISTINCT p2) AS bidirectionalReachableCount
      """
    Then the result should be, in any order:
      | bidirectionalReachableCount |
      | 62358                       |

  Scenario: [13] 反向变长 Incoming KNOWS*1..3 (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH path = (p:Person {id: 8599})<-[:KNOWS*1..3]-(fan:Person)
      RETURN count(DISTINCT fan) AS fansReachable
      """
    Then the result should be, in any order:
      | fansReachable |
      | 31            |

  # ============================================================
  # 三、聚合运算与分组
  # ============================================================

  Scenario: [14] [:KNOWS*2] 每人 friend-of-friend 去重计数 Top-10
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person)-[:KNOWS*2]->(p2:Person)
      RETURN p1.id AS personId, p1.firstName AS firstName, count(DISTINCT p2) AS friendOfFriendCount
      ORDER BY friendOfFriendCount DESC
      LIMIT 10
      """
    Then the result should be, in order:
      | personId       | firstName   | friendOfFriendCount |
      | 8599           | 'German'    | 28528               |
      | 29011          | 'Jie'       | 26080               |
      | 2783           | 'Rafael'    | 25789               |
      | 38953          | 'Balbhadra' | 25735               |
      | 9116           | 'Adriaan'   | 25098               |
      | 36226          | 'Wolfgang'  | 24307               |
      | 2199023324479  | 'Cesar'     | 24089               |
      | 35688          | 'Karan'     | 23954               |
      | 2199023262543  | 'Samir'     | 23818               |
      | 2199023269673  | 'Binh'      | 23595               |

  Scenario: [15] 度分布桶聚合
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p:Person)-[:KNOWS]->(f:Person)
      WITH p, count(f) AS degree
      WITH CASE
        WHEN degree <= 5 THEN '0-5'
        WHEN degree <= 20 THEN '6-20'
        WHEN degree <= 100 THEN '21-100'
        WHEN degree <= 500 THEN '101-500'
        ELSE '500+'
      END AS bucket, p
      RETURN bucket, count(p) AS personCount
      ORDER BY bucket
      """
    Then the result should be, in order:
      | bucket    | personCount |
      | '0-5'     | 15863       |
      | '101-500' | 3963        |
      | '21-100'  | 19128       |
      | '500+'    | 220         |
      | '6-20'    | 17960       |

  Scenario: [16] 变长路径 + COLLECT 聚合 (起点 id=8599, 1~2 hop)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p:Person {id: 8599})-[:KNOWS*1..2]->(friend:Person)
      RETURN size(collect(DISTINCT friend.id)) AS totalDistinct
      """
    Then the result should be, in any order:
      | totalDistinct |
      | 28854         |

  Scenario: [17] 多跳 + 聚合 LIKED Comments (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p:Person {id: 8599})-[:KNOWS]->(:Person)-[:LIKES]->(c:Comment)
      RETURN p.id AS personId, count(DISTINCT c) AS likedCommentsViaFriend
      """
    Then the result should be, in any order:
      | personId | likedCommentsViaFriend |
      | 8599     | 170900                 |

  Scenario: [18] 变长 KNOWS*1..2 路径中人 LIKED 的 Comments 去重总数 (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS*1..2]->(p2:Person)-[:LIKES]->(c:Comment)
      RETURN count(DISTINCT c) AS totalLikedComments
      """
    Then the result should be, in any order:
      | totalLikedComments |
      | 537021             |

  Scenario: [19] 2-hop 好友 LIKED Comments 去重 (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p:Person {id: 8599})-[:KNOWS*2]->(fof:Person)
      MATCH (fof)-[:LIKES]->(c:Comment)
      RETURN count(DISTINCT c) AS uniqueCommentsFofLiked
      """
    Then the result should be, in any order:
      | uniqueCommentsFofLiked |
      | 535287                 |

  # ============================================================
  # 四、排序与分页
  # ============================================================

  Scenario: [20] 2-hop 排序+分页 SKIP 0 (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS]->(p2:Person)-[:KNOWS]->(p3:Person)
      RETURN p1.id AS source, p3.id AS friendOfFriend, p3.firstName AS name
      ORDER BY source, friendOfFriend
      SKIP 0 LIMIT 20
      """
    Then the result should be, in order:
      | source | friendOfFriend | name             |
      | 8599   | 9496           | 'Anton'          |
      | 8599   | 9995           | 'Meera'          |
      | 8599   | 10237          | 'Ivan'           |
      | 8599   | 11510          | 'Bernard'        |
      | 8599   | 13177          | 'Denis'          |
      | 8599   | 16411          | 'Brian'          |
      | 8599   | 16514          | 'Faisal Ahmad'   |
      | 8599   | 16885          | 'Mike'           |
      | 8599   | 17158          | 'Dan'            |
      | 8599   | 18103          | 'Muhammad'       |
      | 8599   | 18283          | 'Javier'         |
      | 8599   | 18476          | 'Barbara'        |
      | 8599   | 18639          | 'Gabriel'        |
      | 8599   | 19041          | 'Hsin'           |
      | 8599   | 20279          | 'Bob'            |
      | 8599   | 20305          | 'Jim'            |
      | 8599   | 20305          | 'Jim'            |
      | 8599   | 21125          | 'James'          |
      | 8599   | 21914          | 'Hideki'         |
      | 8599   | 22154          | 'Erik'           |

  Scenario: [21] 2-hop 排序+分页 SKIP 1000 (大偏移量)(起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS]->(p2:Person)-[:KNOWS]->(p3:Person)
      RETURN p1.id AS source, p3.id AS friendOfFriend, p3.firstName AS name
      ORDER BY source, friendOfFriend
      SKIP 1000 LIMIT 10
      """
    Then the result should be, in order:
      | source | friendOfFriend | name          |
      | 8599   | 2199023300227  | 'Alexandre'   |
      | 8599   | 2199023300253  | 'George'      |
      | 8599   | 2199023300284  | 'Sombat'      |
      | 8599   | 2199023300302  | 'Rahul'       |
      | 8599   | 2199023300302  | 'Rahul'       |
      | 8599   | 2199023300302  | 'Rahul'       |
      | 8599   | 2199023300353  | 'Faisal'      |
      | 8599   | 2199023300398  | 'Alex Obanda' |
      | 8599   | 2199023300523  | 'Mike'        |
      | 8599   | 2199023300523  | 'Mike'        |

  Scenario: [22] 2-hop 排序+分页 SKIP 10000 (远端页)(起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS]->(p2:Person)-[:KNOWS]->(p3:Person)
      RETURN p1.id AS source, p3.id AS friendOfFriend, p3.firstName AS name
      ORDER BY source, friendOfFriend
      SKIP 10000 LIMIT 10
      """
    Then the result should be, in order:
      | source | friendOfFriend  | name     |
      | 8599   | 10995116321029  | 'A.'     |
      | 8599   | 10995116321029  | 'A.'     |
      | 8599   | 10995116321029  | 'A.'     |
      | 8599   | 10995116321033  | 'Ismael' |
      | 8599   | 10995116321033  | 'Ismael' |
      | 8599   | 10995116321033  | 'Ismael' |
      | 8599   | 10995116321033  | 'Ismael' |
      | 8599   | 10995116321033  | 'Ismael' |
      | 8599   | 10995116321033  | 'Ismael' |
      | 8599   | 10995116321033  | 'Ismael' |

  Scenario: [23] 多字段排序 (起点 id=8599, 按朋友名+ID升序)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p:Person {id: 8599})-[:KNOWS]->(f:Person)
      RETURN p.id AS personId, p.firstName AS name, f.id AS friendId, f.firstName AS friendName
      ORDER BY friendName ASC, friendId ASC
      LIMIT 15
      """
    Then the result should be, in order:
      | personId | name     | friendId       | friendName  |
      | 8599     | 'German' | 10995116321029 | 'A.'        |
      | 8599     | 'German' | 13194139550033 | 'A.'        |
      | 8599     | 'German' | 13194139582063 | 'A.'        |
      | 8599     | 'German' | 15393162814099 | 'A.'        |
      | 8599     | 'German' | 15393162860387 | 'A.'        |
      | 8599     | 'German' | 17592186117116 | 'A.'        |
      | 8599     | 'German' | 26388279095662 | 'A.'        |
      | 8599     | 'German' | 19791209365974 | 'A. C.'     |
      | 8599     | 'German' | 21990232586903 | 'A. C.'     |
      | 8599     | 'German' | 26388279105121 | 'A. C.'     |
      | 8599     | 'German' | 30786325635969 | 'A. C.'     |
      | 8599     | 'German' | 26388279090938 | 'A. K.'     |
      | 8599     | 'German' | 21990232556410 | 'Aa Ngurah' |
      | 8599     | 'German' | 21990232582666 | 'Aad De'    |
      | 8599     | 'German' | 2199023294459  | 'Aad De'    |

  Scenario: [24] COLLECT 朋友样本 (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p:Person {id: 8599})-[:KNOWS]->(f:Person)
      WITH p, f ORDER BY f.firstName ASC
      RETURN p.firstName AS name, collect(f.firstName)[0..5] AS sampleFriends, count(f) AS totalFriends
      """
    Then the result should be, in any order:
      | name     | sampleFriends                | totalFriends |
      | 'German' | ['A.', 'A.', 'A.', 'A.', 'A.'] | 1455         |

  Scenario: [24b] COLLECT 朋友样本后五个 (起点 id=8599, 按名升序)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p:Person {id: 8599})-[:KNOWS]->(f:Person)
      WITH p, f ORDER BY f.firstName ASC
      RETURN p.firstName AS name, collect(f.firstName)[-5..] AS lastFiveFriends, count(f) AS totalFriends
      """
    Then the result should be, in any order:
      | name     | lastFiveFriends                         | totalFriends |
      | 'German' | ['Zhong', 'Zhong', 'Zhong', 'Édouard', 'Đinh Diễm Liên'] | 1455 |

  # ============================================================
  # 五、复杂路径模式
  # ============================================================

  Scenario: [25] 并行路径: KNOWS且LIKES同一Comment (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS]->(p2:Person)
      MATCH (p1)-[:LIKES]->(c:Comment)<-[:LIKES]-(p2)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt   |
      | 30778 |

  Scenario: [26] 笛卡尔交叉: KNOWS × LIKES (起点 id=8599)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS]->(p2:Person)
      MATCH (p1)-[:LIKES]->(po:Post)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt     |
      | 3443985 |

  Scenario: [27] Forum→HAS_MEMBER→Person→KNOWS→Person 混合2-hop
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (f:Forum)-[:HAS_MEMBER]->(p1:Person)-[:KNOWS]->(p2:Person)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt        |
      | 2151830727 |

  Scenario: [28] Comment→REPLY_OF→Post→HAS_CREATOR→Person 回复链
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (c:Comment)-[:REPLY_OF]->(po:Post)-[:HAS_CREATOR]->(p:Person)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt      |
      | 10776102 |

  Scenario: [29] Comment→REPLY_OF*1..5→Comment 嵌套回复 (变长同一类型)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (c1:Comment)-[:REPLY_OF*1..5]->(c2:Comment)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt      |
      | 15736278 |

  Scenario: [30] Message Reply 深度统计
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (c1:Comment)-[:REPLY_OF*]->(root:Post)
      WITH c1, count(*) AS depth
      RETURN max(depth) AS maxReplyDepth, avg(depth) AS avgReplyDepth
      """
    Then the result should be, in any order:
      | maxReplyDepth | avgReplyDepth |
      | 1             | 1.0           |

  Scenario: [31] Forum 成员数排名 Top-10
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (f:Forum)-[:HAS_MEMBER]->(p:Person)
      WITH f, count(p) AS memberCount
      RETURN f.id AS forumId, f.title AS title, memberCount
      ORDER BY memberCount DESC
      LIMIT 10
      """
    Then the result should be, in order:
      | forumId       | title                          | memberCount |
      | 7146829796582 | 'Wall of Lin Zhang'            | 1553        |
      | 549760060067  | 'Wall of Samir Al-Fayez'      | 1528        |
      | 1099512737491 | 'Wall of Ahmad Hosseini'      | 1527        |
      | 4398047646526 | 'Wall of Shweta Rao'          | 1515        |
      | 6597074053451 | 'Wall of Tom Anderson'        | 1514        |
      | 7696585660849 | 'Wall of Arjun Singh'         | 1496        |
      | 7696584544361 | 'Wall of Ayesha Butt'         | 1493        |
      | 549760095045  | 'Wall of Binh Pham'           | 1482        |
      | 8246341417563 | 'Wall of John Rao'            | 1470        |
      | 1092685       | 'Wall of German Calero'       | 1467        |

  Scenario: [32] Person IS_LOCATED_IN Place 层次聚合 Top-10
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p:Person)-[:IS_LOCATED_IN]->(city:City)-[:IS_PART_OF]->(country:Country)
      RETURN country.name AS country, count(p) AS personCount
      ORDER BY personCount DESC
      LIMIT 10
      """
    Then the result should be, in order:
      | country       | personCount |
      | 'China'       | 9634        |
      | 'India'       | 9525        |
      | 'Mexico'      | 2022        |
      | 'Vietnam'     | 2019        |
      | 'Pakistan'    | 1937        |
      | 'Japan'       | 1934        |
      | 'Indonesia'   | 1899        |
      | 'Philippines' | 1894        |
      | 'Germany'     | 1886        |
      | 'Russia'      | 1883        |

  Scenario: [33] HAS_INTEREST Tag 共现 (共同兴趣 via KNOWS)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p:Person)-[:HAS_INTEREST]->(t:Tag)
      WITH p, t
      MATCH (p)-[:KNOWS]-(friend:Person)-[:HAS_INTEREST]->(t)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt     |
      | 3535566 |

  # ============================================================
  # 六、边界与空结果
  # ============================================================

  Scenario: [34] 不存在 Person ID 变长路径返回空
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH path = (p:Person {id: 999999999})-[:KNOWS*1..3]->(p2:Person)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt |
      | 0   |

  Scenario: [35] 存在但无出边 KNOWS 的孤立 Person
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p:Person)
      WHERE NOT EXISTS((p)-[:KNOWS]->(:Person))
      RETURN p.id AS lonelyPersonId, p.firstName AS name
      LIMIT 1
      """
    Then the result count should be [1]

  Scenario: [36] 变长路径 + 中间节点过滤 (排除指定 Person)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH path = (p1:Person {id: 8599})-[:KNOWS*1..3]->(p2:Person)
      WHERE ALL(n IN nodes(path)[1..-1] WHERE n.id <> 2783)
      RETURN p2.id AS reachableId, p2.firstName AS name, length(path) AS hops
      ORDER BY hops, p2.id
      LIMIT 10
      """
    Then the result count should be [10]

  Scenario: [37] 变长路径 + 终点条件 (终点 LIKES Comment)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH path = (p1:Person {id: 8599})-[:KNOWS*1..3]->(p2:Person)
      WHERE EXISTS((p2)-[:LIKES]->(:Comment))
      RETURN p1.id AS source, p2.id AS target, p2.firstName AS name, length(path) AS hops
      ORDER BY hops, source, target
      LIMIT 20
      """
    Then the result count should be [20]

  Scenario: [38] 全部节点满足条件过滤 (非孤立节点路径)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH path = (p1:Person {id: 8599})-[:KNOWS*1..3]->(p2:Person)
      WHERE ALL(p IN nodes(path) WHERE EXISTS((p)-[:KNOWS]-()))
      RETURN p1.id AS source, p2.id AS target, length(path) AS hops
      ORDER BY hops, source, target
      LIMIT 10
      """
    Then the result count should be [10]

  Scenario: [39] 2-hop HAS_CREATOR 全为零的验证 (确认起点朋友均未创建Post)
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (p1:Person {id: 8599})-[:KNOWS]->(p2:Person)
      WHERE EXISTS((p2)-[:HAS_CREATOR]->(:Post))
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt |
      | 0   |

  Scenario: [40] 大结果集 count 验证: 全表 KNOWS 关系数
    Given an already exist graph:
      """
      sf10
      """
    When executing query without error:
      """
      MATCH (:Person)-[:KNOWS]->(:Person)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt    |
      | 1938516 |
