Feature: Relationship properties named like structural fields

  # Regression for matched edges: a user-defined property named "id" (or
  # "src_id") must win over the historical structural-field fallback. Internal
  # relationship ids remain available through id(r). Expected values were
  # verified against Neo4j.

  Background:
    Given an empty graph

  Scenario: r.id and r.src_id read stored properties instead of structural ids
    And having executed:
      """
      CREATE (a:TCKID_A {key: 1})-[r:TCKID_R {id: 42, src_id: 7}]->(b:TCKID_B {key: 2})
      """
    When executing query:
      """
      MATCH ()-[r:TCKID_R]->()
      RETURN r.id AS id, r.src_id AS src_id
      """
    Then the result should be, in any order:
      | id | src_id |
      | 42 | 7      |
    And no side effects
