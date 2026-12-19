import { motion } from 'framer-motion';
import type { Placement } from '../types';
import { chunkColor, formatSize, shortHash } from '../util';

interface Props {
  placement: Placement | null;
  hovered: number | null;
  onHover: (i: number | null) => void;
}

// The file as a horizontal bar split into its chunks — the "broken into pieces"
// view. Segment width is proportional to chunk size (last chunk is short).
export default function ChunkMap({ placement, hovered, onHover }: Props) {
  if (!placement) {
    return <div className="panel-empty">Upload or select a file to see how it splits into chunks.</div>;
  }
  const total = placement.fileSize || 1;

  return (
    <div className="chunkmap">
      <div className="chunkmap-header">
        <span className="mono">{placement.filename}</span>
        <span className="muted">
          {formatSize(placement.fileSize)} · {placement.totalChunks} chunks · CID{' '}
          <span className="mono">{shortHash(placement.cid, 12)}</span>
        </span>
      </div>

      <div className="chunkbar">
        {placement.chunks.map((c) => {
          const w = Math.max((c.size / total) * 100, 4);
          const active = hovered === null || hovered === c.index;
          return (
            <motion.div
              key={c.index}
              className="chunkseg"
              initial={{ opacity: 0, y: 8 }}
              animate={{ opacity: active ? 1 : 0.3, y: 0 }}
              transition={{ delay: c.index * 0.05 }}
              style={{ width: `${w}%`, background: chunkColor(c.index) }}
              onMouseEnter={() => onHover(c.index)}
              onMouseLeave={() => onHover(null)}
              title={`chunk ${c.index} · ${formatSize(c.size)} · ${c.hash}`}
            >
              <span className="chunkseg-idx">{c.index}</span>
            </motion.div>
          );
        })}
      </div>

      <div className="chunklist">
        {placement.chunks.map((c) => (
          <div
            key={c.index}
            className={`chunkrow ${hovered === c.index ? 'hi' : ''}`}
            onMouseEnter={() => onHover(c.index)}
            onMouseLeave={() => onHover(null)}
          >
            <span className="dot" style={{ background: chunkColor(c.index) }} />
            <span className="mono chunkrow-hash">{shortHash(c.hash, 16)}</span>
            <span className="muted">{formatSize(c.size)}</span>
            <span className="chunkrow-nodes">
              {c.nodes.map((n) => (
                <span key={n.addr} className={`nodebadge ${n.role}`}>
                  {n.addr.split(':')[1]} · {n.role}
                </span>
              ))}
            </span>
          </div>
        ))}
      </div>
    </div>
  );
}
