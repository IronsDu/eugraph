Feature: Reused bound variables in later MATCH clauses

  # Regression cases for #405: PathCountFusion must not treat a destination
  # vertex or relationship that is already bound by an earlier MATCH/WITH as a
  # free final hop.  The bound variable is a join constraint, not an outdegree
  # to count.

  Scenario: a destination bound by WITH is not a free path-count hop
    Given an empty graph
    And having executed:
      """
      CREATE (p:Person {name: 'p'})-[:KNOWS]->(t:Person {name: 't'}),
             (p)-[:KNOWS]->(f:Person {name: 'f'}),
             (f)-[:KNOWS]->(t),
             (f)-[:KNOWS]->(u:Person {name: 'u'})
      """
    When executing query:
      """
      MATCH (p:Person {name: 'p'})-[:KNOWS]->(t:Person {name: 't'})
      WITH p, t
      MATCH (p)-[:KNOWS]->(f:Person)-[:KNOWS]->(t)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt |
      | 1   |

  Scenario: a destination bound by an earlier MATCH is not a free path-count hop
    Given an empty graph
    And having executed:
      """
      CREATE (p:Person {name: 'p'})-[:KNOWS]->(t:Person {name: 't'}),
             (p)-[:KNOWS]->(f:Person {name: 'f'}),
             (f)-[:KNOWS]->(t),
             (f)-[:KNOWS]->(u:Person {name: 'u'})
      """
    When executing query:
      """
      MATCH (p:Person {name: 'p'})-[:KNOWS]->(t:Person {name: 't'})
      MATCH (p)-[:KNOWS]->(f:Person)-[:KNOWS]->(t)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt |
      | 1   |

  Scenario: a relationship bound by WITH is not a free path-count hop
    Given an empty graph
    And having executed:
      """
      CREATE (b:Person {name: 'b'})-[:KNOWS]->(d:Person {name: 'd'}),
             (b)-[:KNOWS]->(e:Person {name: 'e'}),
             (d)-[:KNOWS]->(g:Person {name: 'g'}),
             (e)-[:KNOWS]->(f:Person {name: 'f'})
      """
    When executing query:
      """
      MATCH (b:Person {name: 'b'})-[r:KNOWS]->(d:Person {name: 'd'})
      WITH b, r
      MATCH (b)-[:KNOWS]->(x:Person)-[r]->(z)
      RETURN count(*) AS cnt
      """
    Then the result should be, in any order:
      | cnt |
      | 0   |
