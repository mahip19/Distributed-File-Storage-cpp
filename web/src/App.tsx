import { useCallback, useEffect, useRef, useState } from 'react';
import type { Topology, Placement, FileEntry } from './types';
import {
  getTopology, getFiles, uploadFile, getPlacement, deleteFile, downloadUrl,
} from './api';
import RingView from './components/RingView';
import ChunkMap from './components/ChunkMap';
import NodePanel from './components/NodePanel';
import { formatSize } from './util';

export default function App() {
  const [topology, setTopology] = useState<Topology | null>(null);
  const [files, setFiles] = useState<FileEntry[]>([]);
  const [placement, setPlacement] = useState<Placement | null>(null);
  const [hovered, setHovered] = useState<number | null>(null);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const fileInput = useRef<HTMLInputElement>(null);

  const refreshTopology = useCallback(async () => {
    try { setTopology(await getTopology()); } catch { /* gateway not up yet */ }
  }, []);
  const refreshFiles = useCallback(async () => {
    try { setFiles(await getFiles()); } catch { /* ignore */ }
  }, []);

  useEffect(() => {
    refreshTopology();
    refreshFiles();
    const t = setInterval(refreshTopology, 3000); // live cluster health
    return () => clearInterval(t);
  }, [refreshTopology, refreshFiles]);

  const onUpload = async (file: File) => {
    setBusy(true); setError(null); setHovered(null);
    try {
      const p = await uploadFile(file);
      setPlacement(p);
      await refreshFiles();
    } catch (e) {
      setError(e instanceof Error ? e.message : 'upload failed');
    } finally {
      setBusy(false);
    }
  };

  const onSelect = async (name: string) => {
    setBusy(true); setError(null); setHovered(null);
    try { setPlacement(await getPlacement(name)); }
    catch (e) { setError(e instanceof Error ? e.message : 'load failed'); }
    finally { setBusy(false); }
  };

  const onDelete = async (name: string) => {
    await deleteFile(name);
    if (placement?.filename === name) setPlacement(null);
    await refreshFiles();
  };

  const leader = topology?.metadata.find((m) => m.role === 'LEADER');

  return (
    <div className="app">
      <header className="topbar">
        <div className="brand">
          <span className="logo">◈</span>
          <div>
            <h1>Distributed File Storage</h1>
            <p>consistent-hash placement · chain/Raft metadata · chunk-level replication</p>
          </div>
        </div>
        <div className="cluster-pills">
          {topology?.storage.map((s) => (
            <span key={s.addr} className={`pill ${s.alive ? 'up' : 'down'}`}>
              ⛁ {s.addr.split(':')[1]}
            </span>
          ))}
          {topology?.metadata.map((m) => (
            <span key={m.addr} className={`pill ${m.role === 'LEADER' ? 'leader' : m.alive ? 'up' : 'down'}`}>
              ⚑ {m.addr.split(':')[1]} {m.role !== 'down' ? m.role[0] : '✕'}
            </span>
          ))}
        </div>
      </header>

      <div className="layout">
        <aside className="sidebar">
          <section
            className="dropzone"
            onDragOver={(e) => e.preventDefault()}
            onDrop={(e) => {
              e.preventDefault();
              if (e.dataTransfer.files[0]) onUpload(e.dataTransfer.files[0]);
            }}
            onClick={() => fileInput.current?.click()}
          >
            <input
              ref={fileInput} type="file" hidden
              onChange={(e) => e.target.files?.[0] && onUpload(e.target.files[0])}
            />
            <div className="dropzone-icon">⬆</div>
            <div>{busy ? 'Working…' : 'Drop a file or click to upload'}</div>
            <div className="muted small">split into 1 MB chunks · watch them land on the ring</div>
          </section>

          {error && <div className="error">{error}</div>}
          {placement?.timings && (
            <div className="timings">
              <span>chunks {placement.timings.chunkUploadMs}ms</span>
              <span>meta {placement.timings.metadataUploadMs}ms</span>
              <span>total {placement.timings.totalMs}ms</span>
            </div>
          )}

          <h3 className="section-title">Stored files</h3>
          <div className="filelist">
            {files.length === 0 && <div className="muted small">no files yet</div>}
            {files.map((f) => (
              <div
                key={f.filename}
                className={`fileitem ${placement?.filename === f.filename ? 'active' : ''}`}
                onClick={() => onSelect(f.filename)}
              >
                <div className="fileitem-main">
                  <span className="mono">{f.filename}</span>
                  <span className="muted small">{formatSize(f.fileSize)} · {f.totalChunks} chunks</span>
                </div>
                <div className="fileitem-actions">
                  <a href={downloadUrl(f.filename)} onClick={(e) => e.stopPropagation()} title="download">⬇</a>
                  <button onClick={(e) => { e.stopPropagation(); onDelete(f.filename); }} title="delete">✕</button>
                </div>
              </div>
            ))}
          </div>
        </aside>

        <main className="main">
          <div className="ring-wrap">
            <RingView topology={topology} placement={placement} hovered={hovered} onHover={setHovered} />
            <div className="ring-legend">
              <span><i className="lg-line solid" /> primary</span>
              <span><i className="lg-line dashed" /> replica</span>
              <span><i className="lg-dot node" /> storage node</span>
              {leader && <span className="muted">leader: {leader.addr}</span>}
            </div>
          </div>
          <div className="detail">
            <ChunkMap placement={placement} hovered={hovered} onHover={setHovered} />
            <NodePanel topology={topology} placement={placement} hovered={hovered} onHover={setHovered} />
          </div>
        </main>
      </div>
    </div>
  );
}
