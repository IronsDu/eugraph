Feature: EXISTS((pattern)) predicate

  Background:
    Given an empty graph

  Scenario: NOT EXISTS((pattern)) at top level
    Given having executed:
      """
      CREATE (alice:Person {name:'Alice'})-[:KNOWS]->(bob:Person {name:'Bob'}),
             (bob)-[:KNOWS]->(carol:Person {name:'Carol'}),
             (alice)-[:KNOWS]->(dan:Person {name:'Dan'})
      """
    When executing query:
      """
      MATCH (p:Person)
      WHERE NOT EXISTS((p)-[:KNOWS]->(:Person))
      RETURN p.name AS name
      ORDER BY name
      """
    Then the result should be, in order:
      | name    |
      | 'Carol' |
      | 'Dan'   |
    And no side effects

  Scenario: EXISTS((pattern)) with a variable-length path endpoint condition
    Given having executed:
      """
      CREATE (alice:Person {name:'Alice'})-[:KNOWS]->(bob:Person {name:'Bob'}),
             (bob)-[:KNOWS]->(carol:Person {name:'Carol'}),
             (alice)-[:KNOWS]->(dan:Person {name:'Dan'})
      """
    When executing query:
      """
      MATCH path = (p1:Person {name:'Alice'})-[:KNOWS*1..3]->(p2:Person)
      WHERE EXISTS((p2)-[:KNOWS]->(:Person))
      RETURN p2.name AS name, length(path) AS hops
      ORDER BY hops, name
      """
    Then the result should be, in order:
      | name  | hops |
      | 'Bob' | 1    |
    And no side effects

  Scenario: ALL over nodes(path) with EXISTS((pattern))
    Given having executed:
      """
      CREATE (alice:Person {name:'Alice'})-[:KNOWS]->(bob:Person {name:'Bob'}),
             (bob)-[:KNOWS]->(carol:Person {name:'Carol'}),
             (alice)-[:KNOWS]->(dan:Person {name:'Dan'})
      """
    When executing query:
      """
      MATCH path = (p1:Person {name:'Alice'})-[:KNOWS*1..3]->(p2:Person)
      WHERE ALL(p IN nodes(path) WHERE EXISTS((p)-[:KNOWS]-()))
      RETURN p2.name AS target, length(path) AS hops
      ORDER BY hops, target
      """
    Then the result should be, in order:
      | target  | hops |
      | 'Bob'   | 1    |
      | 'Dan'   | 1    |
      | 'Carol' | 2    |
    And no side effects

  Scenario: EXISTS((pattern)) with HAS_CREATOR
    Given having executed:
      """
      CREATE (alice:Person {name:'Alice'})-[:KNOWS]->(bob:Person {name:'Bob'}),
             (bob)-[:KNOWS]->(carol:Person {name:'Carol'}),
             (bob)-[:HAS_CREATOR]->(post:Post {id: 1})
      """
    When executing query:
      """
      MATCH (p1:Person {name:'Alice'})-[:KNOWS]->(p2:Person)
      WHERE EXISTS((p2)-[:HAS_CREATOR]->(:Post))
      RETURN count(*) AS cnt
      """
    Then the result should be, in order:
      | cnt |
      | 1   |
    And no side effects

  Scenario: EXISTS((pattern)) in RETURN and CASE
    Given having executed:
      """
      CREATE (alice:Person {name:'Alice'})-[:KNOWS]->(bob:Person {name:'Bob'}),
             (bob)-[:KNOWS]->(carol:Person {name:'Carol'}),
             (alice)-[:KNOWS]->(dan:Person {name:'Dan'})
      """
    When executing query:
      """
      MATCH (p:Person)
      RETURN p.name AS name,
             EXISTS((p)-[:KNOWS]->()) AS has_out,
             CASE WHEN EXISTS((p)-[:KNOWS]->()) THEN 'yes' ELSE 'no' END AS result
      ORDER BY name
      """
    Then the result should be, in order:
      | name    | has_out | result |
      | 'Alice' | true    | 'yes'  |
      | 'Bob'   | true    | 'yes'  |
      | 'Carol' | false   | 'no'   |
      | 'Dan'   | false   | 'no'   |
    And no side effects
