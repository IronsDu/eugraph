Feature: Relationship properties named like structural fields

  # Relationship properties are weak per instance: a relationship type does
  # not guarantee that every instance carries "id" or "src_id". Property access
  # is therefore always a property access (missing -> null), never a structural
  # field fallback. Internal ids remain available through id(r). Expected
  # values were verified against Neo4j.

  Background:
    Given an empty graph

  Scenario: r.id and r.src_id read stored user properties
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

  Scenario: instances of the same relationship type may differ in property presence
    And having executed:
      """
      CREATE (a:TCKID_A {key: 1})-[:TCKID_R {id: 42}]->(b:TCKID_B {key: 2}),
             (c:TCKID_A {key: 3})-[:TCKID_R]->(d:TCKID_B {key: 4})
      """
    When executing query:
      """
      MATCH (a:TCKID_A)-[r:TCKID_R]->(b:TCKID_B)
      RETURN r.id AS id
      """
    Then the result should be, in any order:
      | id   |
      | 42   |
      | null |
    And no side effects

  Scenario: a relationship type with no id property returns null
    And having executed:
      """
      CREATE (a:TCKID_A)-[:TCKID_NO_ID]->(b:TCKID_B)
      """
    When executing query:
      """
      MATCH ()-[r:TCKID_NO_ID]->()
      RETURN r.id AS id
      """
    Then the result should be, in any order:
      | id   |
      | null |
    And no side effects
