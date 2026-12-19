import { motion } from 'framer-motion';
import type { Topology, Placement } from '../types';
import { chunkColor, ringXY, shortHash } from '../util';

interface Props {
  topology: Topology | null;
  placement: Placement | null;
  hovered: number | null;
  onHover: (i: number | null) => void;
}

const SIZE = 520;
const CX = SIZE / 2;
const CY = SIZE / 2;
const R = 190; // node ring radius
const CHUNK_R = 120; // chunk dots sit on an inner ring

// Consistent-hash ring: storage nodes placed around the circle, each chunk
// plotted at its own hash angle with lines to the primary + replica nodes it
// lands on. This is the literal picture of "where the pieces are stored".
export default function RingView({ topology, placement, hovered, onHover }: Props) {
  if (!topology) return <div className="ring-empty">Loading cluster…</div>;

  const nodePt = (angle01: number) => ringXY(angle01, CX, CY, R);
  const chunkPt = (angle01: number) => ringXY(angle01, CX, CY, CHUNK_R);

  return (
    <svg viewBox={`0 0 ${SIZE} ${SIZE}`} className="ring-svg">
      {/* ring track */}
      <circle cx={CX} cy={CY} r={R} className="ring-track" />
      <circle cx={CX} cy={CY} r={CHUNK_R} className="ring-track-inner" />
      <text x={CX} y={CY - 6} className="ring-center-label">HASH RING</text>
      <text x={CX} y={CY + 14} className="ring-center-sub">
        RF={topology.replicationFactor}
      </text>

      {/* chunk -> node connection lines (highlighted when hovering a chunk) */}
      {placement?.chunks.map((c) => {
        const cp = chunkPt(c.angle01);
        return c.nodes.map((n) => {
          const np = nodePt(n.angle01);
          const active = hovered === null || hovered === c.index;
          return (
            <line
              key={`${c.index}-${n.addr}-${n.role}`}
              x1={cp.x} y1={cp.y} x2={np.x} y2={np.y}
              stroke={chunkColor(c.index)}
              strokeWidth={n.role === 'primary' ? 2 : 1}
              strokeDasharray={n.role === 'replica' ? '4 4' : undefined}
              opacity={active ? 0.7 : 0.08}
            />
          );
        });
      })}

      {/* storage nodes */}
      {topology.storage.map((n) => {
        const p = nodePt(n.angle01);
        return (
          <g key={n.addr}>
            <circle
              cx={p.x} cy={p.y} r={16}
              className={`ring-node ${n.alive ? 'alive' : 'dead'}`}
            />
            <text x={p.x} y={p.y + 4} className="ring-node-label">
              {n.addr.split(':')[1]}
            </text>
          </g>
        );
      })}

      {/* chunk dots (animate in on new placement) */}
      {placement?.chunks.map((c) => {
        const cp = chunkPt(c.angle01);
        const active = hovered === null || hovered === c.index;
        return (
          <motion.g
            key={`chunk-${c.index}-${c.hash}`}
            initial={{ scale: 0, opacity: 0 }}
            animate={{ scale: 1, opacity: 1 }}
            transition={{ delay: c.index * 0.08, type: 'spring', stiffness: 260, damping: 18 }}
            onMouseEnter={() => onHover(c.index)}
            onMouseLeave={() => onHover(null)}
            style={{ cursor: 'pointer' }}
          >
            <circle
              cx={cp.x} cy={cp.y} r={hovered === c.index ? 11 : 8}
              fill={chunkColor(c.index)}
              opacity={active ? 1 : 0.25}
              stroke="#0b1120" strokeWidth={2}
            />
            <title>
              chunk {c.index} · {shortHash(c.hash, 12)} → {c.nodes.map((n) => n.addr).join(', ')}
            </title>
          </motion.g>
        );
      })}
    </svg>
  );
}
