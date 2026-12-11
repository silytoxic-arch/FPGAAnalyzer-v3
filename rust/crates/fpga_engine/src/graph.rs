//! Iterative (stack-overflow-proof) directed graph algorithms for FPGA RTL analysis:
//! - Tarjan Strongly Connected Components (`O(V + E)`)
//! - Cycle extraction with SCC pre-filtering (for function recursion & combinational feedback)
//! - Kahn topological ordering (`O(V + E)`)

use std::collections::BTreeSet;

/// Computes all Strongly Connected Components of a directed graph (`0..node_count`)
/// using an iterative (non-recursive) Tarjan algorithm in `O(V + E)` time.
pub fn tarjan_scc(node_count: usize, adj: &[Vec<usize>]) -> Vec<Vec<usize>> {
    let mut index_counter: u32 = 0;
    let mut indices = vec![u32::MAX; node_count];
    let mut lowlink = vec![0u32; node_count];
    let mut on_stack = vec![false; node_count];
    let mut tarjan_stack: Vec<usize> = Vec::with_capacity(node_count.min(256));
    let mut sccs: Vec<Vec<usize>> = Vec::new();

    // Explicit call frames: (node, next_edge_index)
    let mut call_stack: Vec<(usize, usize)> = Vec::with_capacity(node_count.min(256));

    for start in 0..node_count {
        if indices[start] != u32::MAX {
            continue;
        }
        indices[start] = index_counter;
        lowlink[start] = index_counter;
        index_counter += 1;
        tarjan_stack.push(start);
        on_stack[start] = true;
        call_stack.push((start, 0));

        while let Some((v, edge_idx)) = call_stack.last_mut() {
            let v_node = *v;
            let e_idx = *edge_idx;
            let neighbors = adj.get(v_node).map(Vec::as_slice).unwrap_or(&[]);
            if e_idx < neighbors.len() {
                *edge_idx += 1;
                let w = neighbors[e_idx];
                if w >= node_count {
                    continue;
                }
                if indices[w] == u32::MAX {
                    indices[w] = index_counter;
                    lowlink[w] = index_counter;
                    index_counter += 1;
                    tarjan_stack.push(w);
                    on_stack[w] = true;
                    call_stack.push((w, 0));
                } else if on_stack[w] {
                    if indices[w] < lowlink[v_node] {
                        lowlink[v_node] = indices[w];
                    }
                }
            } else {
                call_stack.pop();
                if let Some(&(parent, _)) = call_stack.last() {
                    if lowlink[v_node] < lowlink[parent] {
                        lowlink[parent] = lowlink[v_node];
                    }
                }
                if lowlink[v_node] == indices[v_node] {
                    let mut comp = Vec::new();
                    while let Some(w) = tarjan_stack.pop() {
                        on_stack[w] = false;
                        comp.push(w);
                        if w == v_node {
                            break;
                        }
                    }
                    sccs.push(comp);
                }
            }
        }
    }
    sccs
}

/// Finds elementary cycles in `0..node_count` deduplicated by node set, matching
/// the exact semantics of C++ `functionRecursion` while pre-pruning acyclic nodes
/// via `O(V + E)` iterative Tarjan SCC.
pub fn find_cycles_dedup_by_nodes(node_count: usize, adj: &[Vec<usize>]) -> Vec<Vec<usize>> {
    let sccs = tarjan_scc(node_count, adj);
    let mut node_scc = vec![usize::MAX; node_count];
    let mut cyclic_scc = vec![false; sccs.len()];

    for (scc_id, comp) in sccs.iter().enumerate() {
        for &u in comp {
            node_scc[u] = scc_id;
        }
        if comp.len() > 1 {
            cyclic_scc[scc_id] = true;
        } else if comp.len() == 1 {
            let u = comp[0];
            if adj
                .get(u)
                .is_some_and(|nbrs| nbrs.iter().any(|&w| w == u))
            {
                cyclic_scc[scc_id] = true;
            }
        }
    }

    let mut reported: BTreeSet<Vec<usize>> = BTreeSet::new();
    let mut cycles: Vec<Vec<usize>> = Vec::new();
    let mut in_path = vec![false; node_count];
    let mut path: Vec<usize> = Vec::new();
    let mut dfs_stack: Vec<(usize, usize)> = Vec::new();

    for start in 0..node_count {
        let scc_id = node_scc[start];
        if scc_id == usize::MAX || !cyclic_scc[scc_id] {
            continue;
        }
        let scc_size = sccs[scc_id].len();
        path.clear();
        dfs_stack.clear();
        in_path[start] = true;
        path.push(start);
        dfs_stack.push((start, 0));

        while let Some((cur, edge_idx)) = dfs_stack.last_mut() {
            let cur_node = *cur;
            let e_idx = *edge_idx;
            let nbrs = adj.get(cur_node).map(Vec::as_slice).unwrap_or(&[]);
            if e_idx < nbrs.len() {
                *edge_idx += 1;
                let nxt = nbrs[e_idx];
                if nxt >= node_count || node_scc[nxt] != scc_id {
                    continue;
                }
                if nxt == start {
                    let mut key = path.clone();
                    key.sort_unstable();
                    if reported.insert(key) {
                        cycles.push(path.clone());
                    }
                } else if nxt > start && !in_path[nxt] && path.len() < scc_size {
                    in_path[nxt] = true;
                    path.push(nxt);
                    dfs_stack.push((nxt, 0));
                }
            } else {
                dfs_stack.pop();
                if let Some(popped) = path.pop() {
                    in_path[popped] = false;
                }
            }
        }
    }
    cycles
}

/// Kahn topological sort returning `Some(order)` for DAGs, or `None` if a cycle exists.
pub fn topological_sort(node_count: usize, adj: &[Vec<usize>]) -> Option<Vec<usize>> {
    let mut indegree = vec![0usize; node_count];
    for nbrs in adj.iter().take(node_count) {
        for &v in nbrs {
            if v < node_count {
                indegree[v] += 1;
            }
        }
    }
    let mut queue = std::collections::VecDeque::new();
    for (u, &deg) in indegree.iter().enumerate() {
        if deg == 0 {
            queue.push_back(u);
        }
    }
    let mut order = Vec::with_capacity(node_count);
    while let Some(u) = queue.pop_front() {
        order.push(u);
        if let Some(nbrs) = adj.get(u) {
            for &v in nbrs {
                if v < node_count {
                    indegree[v] -= 1;
                    if indegree[v] == 0 {
                        queue.push_back(v);
                    }
                }
            }
        }
    }
    if order.len() == node_count {
        Some(order)
    } else {
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn handles_deep_5000_node_chain_without_stack_overflow() {
        let n = 5000usize;
        let mut adj = vec![Vec::new(); n];
        for i in 0..n - 1 {
            adj[i].push(i + 1);
        }
        adj[n - 1].push(0); // single giant 5000-node cycle
        let sccs = tarjan_scc(n, &adj);
        assert_eq!(sccs.len(), 1);
        assert_eq!(sccs[0].len(), n);
        assert!(topological_sort(n, &adj).is_none());
    }

    #[test]
    fn finds_self_loop_and_mutual_recursion_cycles() {
        // 0 -> 0 (self-loop), 1 <-> 2 (mutual), 3 -> 1 (acyclic feeder)
        let adj = vec![vec![0], vec![2], vec![1], vec![1]];
        let cycles = find_cycles_dedup_by_nodes(4, &adj);
        assert_eq!(cycles, vec![vec![0], vec![1, 2]]);
    }
}
