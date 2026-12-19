package android.util;

import java.io.*;

public final class JsonWriter implements Closeable, Flushable {
    private final com.google.gson.stream.JsonWriter w;

    public JsonWriter(Writer out) {
        this.w = new com.google.gson.stream.JsonWriter(out);
    }

    public void setIndent(String indent) { w.setIndent(indent); }
    public void setLenient(boolean lenient) { w.setLenient(lenient); }
    public boolean isLenient() { return w.isLenient(); }
    public JsonWriter beginArray() throws IOException { w.beginArray(); return this; }
    public JsonWriter endArray() throws IOException { w.endArray(); return this; }
    public JsonWriter beginObject() throws IOException { w.beginObject(); return this; }
    public JsonWriter endObject() throws IOException { w.endObject(); return this; }
    public JsonWriter name(String name) throws IOException { w.name(name); return this; }
    public JsonWriter value(String value) throws IOException { w.value(value); return this; }
    public JsonWriter nullValue() throws IOException { w.nullValue(); return this; }
    public JsonWriter value(boolean value) throws IOException { w.value(value); return this; }
    public JsonWriter value(double value) throws IOException { w.value(value); return this; }
    public JsonWriter value(long value) throws IOException { w.value(value); return this; }
    public JsonWriter value(Number value) throws IOException { w.value(value); return this; }
    @Override public void flush() throws IOException { w.flush(); }
    @Override public void close() throws IOException { w.close(); }
}
