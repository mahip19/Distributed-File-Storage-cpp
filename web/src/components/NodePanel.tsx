import type { Topology, Placement } from '../types';
import { chunkColor } from '../util';

interface Props {
  topology: Topology | null;
  placement: Placement | null;
  hovered: number | null;
  onHover: (i: number | null) => void;
}

// One card per storage node showing exactly which chunks it holds and whether
// it is the primary or a replica for each — the "where is each piece" ledger.
export default function NodePanel({ topology, placement, hovered, onHover }: Props) {
  if (!topology) return null;

  return (
    <div className="nodepanels">
      {topology.storage.map((node) => {
        const held =
          placement?.chunks
            .map((c) => {
              const ref = c.nodes.find((n) => n.addr === node.addr);
              return ref ? { index: c.index, role: ref.role } : null;
            })
            .filter(Boolean) ?? [];
        return (
          <div key={node.addr} className="nodecard">
            <div className="nodecard-head">
              <span className={`status-dot ${node.alive ? 'up' : 'down'}`} />
              <span className="mono">{node.addr}</span>
              <span className="muted">{held.length} chunks</span>
            </div>
            <div className="nodecard-chunks">
              {held.length === 0 && <span className="muted small">—</span>}
              {held.map((h) => (
                <span
                  key={h!.index}
                  className={`chunkchip ${h!.role} ${hovered === h!.index ? 'hi' : ''}`}
                  style={{ borderColor: chunkColor(h!.index) }}
                  onMouseEnter={() => onHover(h!.index)}
                  onMouseLeave={() => onHover(null)}
                >
                  <span className="dot" style={{ background: chunkColor(h!.index) }} />
                  {h!.index}
                  <span className="chunkchip-role">{h!.role[0].toUpperCase()}</span>
                </span>
              ))}
            </div>
          </div>
        );
      })}
    </div>
  );
}
