Coming from the world of low latency C++ systematic trading and delving into crypto trading, I found a dearth of modern options for http and websocket development. 
Many of the existing options like Boost Beast were older and did not leverage the modern language advancements that have since manifested in C++. For this reason I 
created Medici (Modern Event Driven Interfaces for c++ I/O). Medici is a C++ project in the same spirit as Boost ASIO. It provides thread management, event queues, 
timers, and a comprehensive set of socket implementations for both client and server endpoints. At the moment the project is still in the pre release stage, however
there is significant functional core that is currently driving applications. Some of these apps will be showcased in this readme via links leading up to the initial release.

`EventQueue::getNextActionObject<T>` returns an expected owning pointer to an
object in the queue's reusable payload pool. Move the pointer into the action
that uses it; the object is destroyed and its slot becomes reusable when the
pointer releases it, including if the action is discarded. Allocation can
fail when the pool is full or a producer cannot be registered. Callers may
use `getQueueActionObject<T>` to obtain a heap-allocated fallback; its
callback reports producer-registration errors, but not pool exhaustion.
