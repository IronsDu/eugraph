Feature: Relationship label predicates with LIMIT

  # Regression cases for #445. Label predicates on either endpoint of a
  # fixed-length relationship pattern must be applied before a LIMIT can stop
  # expansion. These scenarios also cover the inline-label + WHERE-label
  # combinations that the label-predicate normalization folds into the pattern.
  # Expected values were verified against Neo4j.

  Background:
    Given an empty graph

  Scenario: WHERE source label with inline destination label and LIMIT
    And having executed:
      """
      CREATE (a:TCK445_A {key: 1})-[:TCK445_R {key: 10}]->(b:TCK445_B {key: 2}),
             (a)-[:TCK445_R {key: 11}]->(:TCK445_C {key: 3}),
             (:TCK445_C {key: 4})-[:TCK445_R {key: 12}]->(b)
      """
    When executing query:
      """
      MATCH (a)-[r:TCK445_R]->(b:TCK445_B)
      WHERE a:TCK445_A
      RETURN r.key AS id
      LIMIT 1
      """
    Then the result should be, in any order:
      | id |
      | 10 |
    And no side effects

  Scenario: Inline source label with WHERE destination label and LIMIT
    And having executed:
      """
      CREATE (a:TCK445_A {key: 1})-[:TCK445_R {key: 10}]->(b:TCK445_B {key: 2}),
             (a)-[:TCK445_R {key: 11}]->(:TCK445_C {key: 3}),
             (:TCK445_C {key: 4})-[:TCK445_R {key: 12}]->(b)
      """
    When executing query:
      """
      MATCH (a:TCK445_A)-[r:TCK445_R]->(b)
      WHERE b:TCK445_B
      RETURN r.key AS id
      LIMIT 1
      """
    Then the result should be, in any order:
      | id |
      | 10 |
    And no side effects

  Scenario: WHERE labels on both endpoints keep every matching row
    And having executed:
      """
      CREATE (a:TCK445_A {key: 1})-[:TCK445_R {key: 10}]->(:TCK445_B {key: 2}),
             (a)-[:TCK445_R {key: 11}]->(:TCK445_B {key: 3}),
             (:TCK445_C {key: 4})-[:TCK445_R {key: 12}]->(:TCK445_B {key: 5})
      """
    When executing query:
      """
      MATCH (a)-[r:TCK445_R]->(b)
      WHERE a:TCK445_A AND b:TCK445_B
      RETURN count(r) AS c
      """
    Then the result should be, in any order:
      | c |
      | 2 |
    And no side effects

  Scenario: WHERE labels on both endpoints are applied before ordered LIMIT
    And having executed:
      """
      CREATE (a:TCK445_A {key: 1})-[:TCK445_R {key: 11}]->(:TCK445_B {key: 3}),
             (a)-[:TCK445_R {key: 10}]->(:TCK445_B {key: 2}),
             (:TCK445_C {key: 4})-[:TCK445_R {key: 12}]->(:TCK445_B {key: 5})
      """
    When executing query:
      """
      MATCH (a)-[r:TCK445_R]->(b)
      WHERE a:TCK445_A AND b:TCK445_B
      RETURN r.key AS id
      ORDER BY id
      LIMIT 1
      """
    Then the result should be, in any order:
      | id |
      | 10 |
    And no side effects
