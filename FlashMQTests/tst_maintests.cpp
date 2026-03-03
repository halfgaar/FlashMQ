/*
This file is part of FlashMQ (https://www.flashmq.org)
Copyright (C) 2021-2023 Wiebe Cazemier

FlashMQ is free software: you can redistribute it and/or modify
it under the terms of The Open Software License 3.0 (OSL-3.0).

See LICENSE for license details.
*/

#include <list>
#include <unordered_map>
#include <sys/sysinfo.h>
#include <fstream>
#include <random>

#include "maintests.h"
#include "testhelpers.h"
#include "flashmqtestclient.h"
#include "conffiletemp.h"
#include "mainappasfork.h"

#include "threadglobals.h"
#include "retainedmessagesdb.h"
#include "utils.h"
#include "exceptions.h"
#include "flashmqtempdir.h"

void MainTests::test_circbuf()
{
    CirBuf buf(64);

    MYCASTCOMPARE(buf.freeSpace(), 63);

    uint write_n = 40;

    char *head = buf.headPtr();
    for (uint i = 0; i < write_n; i++)
    {
        head[i] = i+1;
    }

    buf.advanceHead(write_n);

    QCOMPARE(buf.head, write_n);
    MYCASTCOMPARE(buf.tail, 0);
    QCOMPARE(buf.maxReadSize(), write_n);
    QCOMPARE(buf.maxWriteSize(), (64 - write_n - 1));
    QCOMPARE(buf.freeSpace(), 64 - write_n - 1);

    for (uint i = 0; i < write_n; i++)
    {
        MYCASTCOMPARE(buf.tailPtr()[i], i+1);
    }

    buf.advanceTail(write_n);
    QVERIFY(buf.tail == buf.head);
    QCOMPARE(buf.tail, write_n);
    MYCASTCOMPARE(buf.maxReadSize(), 0);
    QCOMPARE(buf.maxWriteSize(), (64 - write_n)); // no longer -1, because the head can point to 0 afterwards
    MYCASTCOMPARE(buf.freeSpace(), 63);

    write_n = buf.maxWriteSize();

    head = buf.headPtr();
    for (uint i = 0; i < write_n; i++)
    {
        head[i] = i+1;
    }
    buf.advanceHead(write_n);

    MYCASTCOMPARE(buf.head, 0);

    // Now write more, starting at the beginning.

    write_n = buf.maxWriteSize();

    head = buf.headPtr();
    for (uint i = 0; i < write_n; i++)
    {
        head[i] = i+100; // Offset by 100 so we can see if we overwrite the tail
    }
    buf.advanceHead(write_n);

    QCOMPARE(buf.tailPtr()[0], 1); // Did we not overwrite the tail?
    QCOMPARE(buf.head, buf.tail - 1);

}



void MainTests::test_circbuf_unwrapped_doubling()
{
    CirBuf buf(64);

    int w = 63;

    char *head = buf.headPtr();
    for (int i = 0; i < w; i++)
    {
        head[i] = i+1;
    }
    buf.advanceHead(63);

    char *tail = buf.tailPtr();
    for (int i = 0; i < w; i++)
    {
        QCOMPARE(tail[i], i+1);
    }
    QCOMPARE(buf.buf[63], 0); // Vacant place, because of the circulerness.

    MYCASTCOMPARE(buf.head, 63);
    MYCASTCOMPARE(buf.freeSpace(), 0);

    buf.doubleCapacity();
    tail = buf.tailPtr();

    for (int i = 0; i < w; i++)
    {
        QCOMPARE(tail[i], i+1);
    }

    for (int i = 63; i < 127; i++)
    {
        QCOMPARE(tail[i], 5);
    }

    QCOMPARE(tail[127], 68);

    MYCASTCOMPARE(buf.tail, 0);
    MYCASTCOMPARE(buf.head, 63);
    MYCASTCOMPARE(buf.maxWriteSize(), 64);
    MYCASTCOMPARE(buf.maxReadSize(), 63);
}

void MainTests::test_circbuf_wrapped_doubling()
{
    CirBuf buf(64);

    int w = 40;

    char *head = buf.headPtr();
    for (int i = 0; i < w; i++)
    {
        head[i] = i+1;
    }
    buf.advanceHead(w);

    MYCASTCOMPARE(buf.tail, 0);
    MYCASTCOMPARE(buf.head, w);
    MYCASTCOMPARE(buf.maxReadSize(), 40);
    MYCASTCOMPARE(buf.maxWriteSize(), 23);

    buf.advanceTail(40);

    MYCASTCOMPARE(buf.maxWriteSize(), 24);

    head = buf.headPtr();
    for (int i = 0; i < 24; i++)
    {
        head[i] = 99;
    }
    buf.advanceHead(24);

    MYCASTCOMPARE(buf.tail, 40);
    MYCASTCOMPARE(buf.head, 0);
    MYCASTCOMPARE(buf.maxReadSize(), 24);
    MYCASTCOMPARE(buf.maxWriteSize(), 39);

    // Now write a little more, which starts at the start

    head = buf.headPtr();
    for (int i = 0; i < 10; i++)
    {
        head[i] = 88;
    }
    buf.advanceHead(10);
    MYCASTCOMPARE(buf.head, 10);

    buf.doubleCapacity();

    // The 88's that were appended at the start, should now appear at the end;
    for (int i = 64; i < 74; i++)
    {
        MYCASTCOMPARE(buf.buf[i], 88);
    }

    MYCASTCOMPARE(buf.tail, 40);
    MYCASTCOMPARE(buf.head, 74);
}

void MainTests::test_circbuf_full_wrapped_buffer_doubling()
{
    CirBuf buf(64);

    buf.head = 10;
    buf.tail = 10;

    memset(buf.headPtr(), 1, buf.maxWriteSize());
    buf.advanceHead(buf.maxWriteSize());
    memset(buf.headPtr(), 2, buf.maxWriteSize());
    buf.advanceHead(buf.maxWriteSize());

    for (int i = 0; i < 9; i++)
    {
        QCOMPARE(buf.buf[i], 2);
    }

    QCOMPARE(buf.buf[9], 0);

    for (int i = 10; i < 64; i++)
    {
        QCOMPARE(buf.buf[i], 1);
    }

    QVERIFY(true);

    buf.doubleCapacity();

    // The places where value was 1 are the same
    for (int i = 10; i < 64; i++)
    {
        QCOMPARE(buf.buf[i], 1);
    }

    // The nine 2's have been moved to the end
    for (int i = 64; i < 73; i++)
    {
        QCOMPARE(buf.buf[i], 2);
    }

    // The rest are our debug 5.
    for (int i = 73; i < 128; i++)
    {
        QCOMPARE(buf.buf[i], 5);
    }

    QVERIFY(true);
}

void MainTests::test_cirbuf_vector_methods()
{
    std::vector<char> source(47);
    getrandom(source.data(), source.size(), 0);

    CirBuf target(8);

    for (int i = 0; i < 4096; i++)
    {
        target.writerange(source.begin(), source.end());
        FMQ_COMPARE(target.usedBytes(), source.size());
        std::vector<char> peeked = target.peekAllToVector();
        std::vector<char> reread = i % 2 == 0 ? target.readToVector(source.size()) : target.readAllToVector();
        FMQ_COMPARE(reread, source);
        FMQ_COMPARE(peeked, source);
        FMQ_COMPARE(target.usedBytes(), static_cast<uint32_t>(0));
        FMQ_COMPARE(target.freeSpace(), static_cast<uint32_t>(63));

        if (i % 64 == 0)
            target.resetCapacity(8);
    }
}

void MainTests::test_validSubscribePath()
{
    QVERIFY(isValidSubscribePath("one/two/three"));
    QVERIFY(isValidSubscribePath("one//three"));
    QVERIFY(isValidSubscribePath("one/+/three"));
    QVERIFY(isValidSubscribePath("one/+/#"));
    QVERIFY(isValidSubscribePath("#"));
    QVERIFY(isValidSubscribePath("///"));
    QVERIFY(isValidSubscribePath("//#"));
    QVERIFY(isValidSubscribePath("+"));
    QVERIFY(isValidSubscribePath(""));
    QVERIFY(isValidSubscribePath("hello"));

    QVERIFY(isValidSubscribePath("$SYS/hello"));
    QVERIFY(isValidSubscribePath("hello/$SYS")); // Hmm, is this valid?

    QVERIFY(!isValidSubscribePath("one/tw+o/three"));
    QVERIFY(!isValidSubscribePath("one/+o/three"));
    QVERIFY(!isValidSubscribePath("one/a+/three"));
    QVERIFY(!isValidSubscribePath("#//three"));
    QVERIFY(!isValidSubscribePath("#//+"));
    QVERIFY(!isValidSubscribePath("one/#/+"));

    QVERIFY(!isValidSubscribePath("one/two#"));
    QVERIFY(!isValidSubscribePath("one/two#/three"));
    QVERIFY(!isValidSubscribePath("one/asdf+/+"));
    QVERIFY(!isValidSubscribePath("+one/asdf+/+"));
}

void MainTests::test_various_packet_sizes()
{
    std::vector<ProtocolVersion> protocols {ProtocolVersion::Mqtt311, ProtocolVersion::Mqtt5};
    std::list<std::string> payloads {std::string(8000,3), std::string(10*1024*1024, 5)};

    for (const ProtocolVersion senderVersion : protocols)
    {
        for (const ProtocolVersion receiverVersion : protocols)
        {
            for (const std::string &payload : payloads)
            {
                FlashMQTestClient sender;
                FlashMQTestClient receiver;

                std::string topic = "hugepacket";

                sender.start();
                sender.connectClient(senderVersion);

                receiver.start();
                receiver.connectClient(receiverVersion);
                receiver.subscribe(topic, 0);

                sender.publish(topic, payload, 0);
                receiver.waitForMessageCount(1, 2);

                auto ro = receiver.receivedObjects.lock();

                MYCASTCOMPARE(ro->receivedPublishes.size(), 1);

                MqttPacket &msg = ro->receivedPublishes.front();
                QCOMPARE(msg.getPayloadCopy(), payload);
                QVERIFY(!msg.getRetain());
            }
        }
    }
}

void MainTests::test_acl_tree()
{
    AclTree aclTree;

    aclTree.addTopic("one/two/#", AclGrant::ReadWrite, AclTopicType::Strings);
    aclTree.addTopic("one/two/three", AclGrant::Deny, AclTopicType::Strings);
    aclTree.addTopic("a/+/c", AclGrant::Read, AclTopicType::Strings);
    aclTree.addTopic("1/+/3", AclGrant::ReadWrite, AclTopicType::Strings);
    aclTree.addTopic("1/blocked/3", AclGrant::Deny, AclTopicType::Strings);
    aclTree.addTopic("cat/+/dog", AclGrant::Write, AclTopicType::Strings);
    aclTree.addTopic("cat/blocked/dog", AclGrant::Deny, AclTopicType::Strings);
    aclTree.addTopic("cat/blocked/dog/bla/bla/#", AclGrant::Deny, AclTopicType::Strings);
    aclTree.addTopic("cat/turtle/dog/%u/bla/#", AclGrant::ReadWrite, AclTopicType::Strings);
    aclTree.addTopic("fish/turtle/dog/%u/bla/#", AclGrant::ReadWrite, AclTopicType::Strings, "john");
    aclTree.addTopic("fish/turtle/dog/%u/bla/#", AclGrant::ReadWrite, AclTopicType::Strings, "AAA");

    QCOMPARE(aclTree.findPermission(splitToVector("one/two", '/'), AclGrant::Read, "", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("one/two/four", '/'), AclGrant::Read, "", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("one/two/four/five/six", '/'), AclGrant::Read, "", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("one/two/four/five/six", '/'), AclGrant::Write, "", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("one/two/three", '/'), AclGrant::Read, "", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("asdf", '/'), AclGrant::Read, "", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("a/b/c", '/'), AclGrant::Read, "", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("a/b/c", '/'), AclGrant::Write, "", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("a/wildcardmatch/c", '/'), AclGrant::Read, "", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("1/2/3", '/'), AclGrant::Read, "", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("1/2/3", '/'), AclGrant::Write, "", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("1/wildcardmatch/3", '/'), AclGrant::Write, "", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("1/wildcardmatch/3", '/'), AclGrant::Read, "", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("cat/2/dog", '/'), AclGrant::Write, "", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("cat/2/dog", '/'), AclGrant::Read, "", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("cat/blocked/dog", '/'), AclGrant::Write, "", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("cat/blocked/dog", '/'), AclGrant::Read, "", "clientid"), AuthResult::acl_denied);

    // Test that wildcards aren't replaced here
    QCOMPARE(aclTree.findPermission(splitToVector("cat/turtle/dog/%u/bla/sdf", '/'), AclGrant::Read, "", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("fish/turtle/dog/%u/bla/sdf", '/'), AclGrant::Read, "john", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("fish/turtle/dog/john/bla/sdf", '/'), AclGrant::Read, "john", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("fish/turtle/dog/AAA/bla/sdf", '/'), AclGrant::Read, "AAA", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("fish/turtle/dog/john/bla/sdf", '/'), AclGrant::Read, "john", "clientid"), AuthResult::acl_denied);

}

void MainTests::test_acl_tree2()
{
    AclTree aclTree;

    aclTree.addTopic("one/two/#", AclGrant::ReadWrite, AclTopicType::Strings);
    aclTree.addTopic("one/two/three", AclGrant::Deny, AclTopicType::Strings);
    aclTree.addTopic("one/two/three", AclGrant::ReadWrite, AclTopicType::Strings, "Metusalem");
    aclTree.addTopic("a/+/c", AclGrant::Read, AclTopicType::Strings);
    aclTree.addTopic("1/+/3", AclGrant::ReadWrite, AclTopicType::Strings);
    aclTree.addTopic("1/blocked/3", AclGrant::Deny, AclTopicType::Strings);
    aclTree.addTopic("cat/+/dog", AclGrant::Write, AclTopicType::Strings);
    aclTree.addTopic("cat/blocked/dog", AclGrant::Deny, AclTopicType::Strings);
    aclTree.addTopic("cat/blocked/dog/bla/bla/#", AclGrant::Deny, AclTopicType::Strings);

    // Test all these with a user, which should be denied.
    QCOMPARE(aclTree.findPermission(splitToVector("one/two", '/'), AclGrant::Read, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("one/two/four", '/'), AclGrant::Read, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("one/two/four/five/six", '/'), AclGrant::Read, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("one/two/four/five/six", '/'), AclGrant::Write, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("one/two/three", '/'), AclGrant::Read, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("asdf", '/'), AclGrant::Read, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("a/b/c", '/'), AclGrant::Read, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("a/b/c", '/'), AclGrant::Write, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("a/wildcardmatch/c", '/'), AclGrant::Read, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("1/2/3", '/'), AclGrant::Read, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("1/2/3", '/'), AclGrant::Write, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("1/wildcardmatch/3", '/'), AclGrant::Write, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("1/wildcardmatch/3", '/'), AclGrant::Read, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("cat/2/dog", '/'), AclGrant::Write, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("cat/2/dog", '/'), AclGrant::Read, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("cat/blocked/dog", '/'), AclGrant::Write, "a", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("cat/blocked/dog", '/'), AclGrant::Read, "a", "clientid"), AuthResult::acl_denied);

    QCOMPARE(aclTree.findPermission(splitToVector("one/two/three", '/'), AclGrant::Read, "Metusalem", "clientid"), AuthResult::success);
}

void MainTests::test_acl_patterns_username()
{
    AclTree aclTree;

    aclTree.addTopic("one/%u/three", AclGrant::ReadWrite, AclTopicType::Patterns);
    aclTree.addTopic("a/%u/c", AclGrant::Read, AclTopicType::Patterns);
    aclTree.addTopic("d/%u/f/#", AclGrant::Read, AclTopicType::Patterns);
    aclTree.addTopic("one/Jheronimus/three", AclGrant::Deny, AclTopicType::Strings);
    aclTree.addTopic("one/santaclause/three", AclGrant::Deny, AclTopicType::Strings, "santaclause");
    aclTree.addTopic("%u/#", AclGrant::ReadWrite, AclTopicType::Patterns);

    // Succeeds, because the anonymous deny should have no effect on the authenticated ACL check, so it checks the pattern based.
    QCOMPARE(aclTree.findPermission(splitToVector("one/Jheronimus/three", '/'), AclGrant::Read, "Jheronimus", "clientid"), AuthResult::success);

    // The fixed-strings deny for 'santaclause' should override the pattern based ReadWrite.
    QCOMPARE(aclTree.findPermission(splitToVector("one/santaclause/three", '/'), AclGrant::Read, "santaclause", "clientid"), AuthResult::acl_denied);

    aclTree.addTopic("some/thing", AclGrant::ReadWrite, AclTopicType::Strings, "Rembrandt");
    aclTree.addTopic("some/thing", AclGrant::ReadWrite, AclTopicType::Patterns);

    QCOMPARE(aclTree.findPermission(splitToVector("one/Jheronimus/three", '/'), AclGrant::Read, "Jheronimus", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("one/Theo/three", '/'), AclGrant::Read, "Jheronimus", "clientid"), AuthResult::acl_denied);

    QCOMPARE(aclTree.findPermission(splitToVector("a/Jheronimus/c", '/'), AclGrant::Read, "Jheronimus", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("a/NotJheronimus/c", '/'), AclGrant::Read, "Jheronimus", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("a/Jheronimus/c", '/'), AclGrant::Write, "Jheronimus", "clientid"), AuthResult::acl_denied);

    QCOMPARE(aclTree.findPermission(splitToVector("d/Jheronimus/f", '/'), AclGrant::Read, "Jheronimus", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("d/Jheronimus/f/A", '/'), AclGrant::Read, "Jheronimus", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("d/Jheronimus/f/A/B", '/'), AclGrant::Read, "Jheronimus", "clientid"), AuthResult::success);

    // Repeat the test, but now with a user for which there is also an unrelated user specific ACL.

    QCOMPARE(aclTree.findPermission(splitToVector("one/Rembrandt/three", '/'), AclGrant::Read, "Rembrandt", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("one/Theo/three", '/'), AclGrant::Read, "Rembrandt", "clientid"), AuthResult::acl_denied);

    QCOMPARE(aclTree.findPermission(splitToVector("a/Rembrandt/c", '/'), AclGrant::Read, "Rembrandt", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("a/NotRembrandt/c", '/'), AclGrant::Read, "Rembrandt", "clientid"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("a/Rembrandt/c", '/'), AclGrant::Write, "Rembrandt", "clientid"), AuthResult::acl_denied);

    QCOMPARE(aclTree.findPermission(splitToVector("d/Rembrandt/f", '/'), AclGrant::Read, "Rembrandt", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("d/Rembrandt/f/A", '/'), AclGrant::Read, "Rembrandt", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("d/Rembrandt/f/A/B", '/'), AclGrant::Read, "Rembrandt", "clientid"), AuthResult::success);

    QCOMPARE(aclTree.findPermission(splitToVector("Rembrandt", '/'), AclGrant::Read, "Rembrandt", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("Rembrandt", '/'), AclGrant::Write, "Rembrandt", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("Rembrandt/wer", '/'), AclGrant::Read, "Rembrandt", "clientid"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("Rembrandt/eee", '/'), AclGrant::Write, "Rembrandt", "clientid"), AuthResult::success);

}

void MainTests::test_acl_patterns_clientid()
{
    AclTree aclTree;

    aclTree.addTopic("one/%c/three", AclGrant::ReadWrite, AclTopicType::Patterns);
    aclTree.addTopic("a/%c/c", AclGrant::Read, AclTopicType::Patterns);
    aclTree.addTopic("d/%c/f/#", AclGrant::Read, AclTopicType::Patterns);

    QCOMPARE(aclTree.findPermission(splitToVector("one/clientid_one/three", '/'), AclGrant::Read, "foo", "clientid_one"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("one/clientid_two/three", '/'), AclGrant::Read, "foo", "clientid_one"), AuthResult::acl_denied);

    QCOMPARE(aclTree.findPermission(splitToVector("a/clientid_one/c", '/'), AclGrant::Read, "foo", "clientid_one"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("a/not_clientidone/c", '/'), AclGrant::Read, "foo", "clientid_one"), AuthResult::acl_denied);
    QCOMPARE(aclTree.findPermission(splitToVector("a/clientid_one/c", '/'), AclGrant::Write, "foo", "clientid_one"), AuthResult::acl_denied);

    QCOMPARE(aclTree.findPermission(splitToVector("d/clientid_one/f", '/'), AclGrant::Read, "foo", "clientid_one"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("d/clientid_one/f/A", '/'), AclGrant::Read, "foo", "clientid_one"), AuthResult::success);
    QCOMPARE(aclTree.findPermission(splitToVector("d/clientid_one/f/A/B", '/'), AclGrant::Read, "foo", "clientid_one"), AuthResult::success);
}

/**
 * @brief MainTests::test_loading_acl_file was created because assertions in it failed when publishing $SYS topics were passed through the ACL
 * layer. That's why it seemingly doesn't do anything.
 */
void MainTests::test_loading_acl_file()
{
    ConfFileTemp aclFile;
    aclFile.writeLine("topic readwrite one/two");
    aclFile.closeFile();

    ConfFileTemp confFile;
    confFile.writeLine("mosquitto_acl_file " + aclFile.getFilePath());
    confFile.closeFile();

    std::vector<std::string> args {"--config-file", confFile.getFilePath()};

    cleanup();
    init(args);

    usleep(1000000);

    QVERIFY(true);
}

void MainTests::test_split()
{
    std::list<std::string> topics;
    topics.push_back("one/two/threeabcasdfasdf/koe");
    topics.push_back("/two/threeabcasdfasdf/koe"); // Test empty component.
    topics.push_back("//two/threeabcasdfasdf/koe"); // Test two empty components.
    topics.push_back("//1234567890abcde/bla/koe"); // Test two empty components, 15 char topic (one byte short of 16 alignment).
    topics.push_back("//1234567890abcdef/bla/koe"); // Test two empty components, 16 char topic
    topics.push_back("//1234567890abcdefg/bla/koe"); // Test two empty components, 17 char topic
    topics.push_back("//1234567890abcdefg/1234567890abcdefg/koe"); // Test two empty components, two 17 char topics
    topics.push_back("//1234567890abcdef/1234567890abcdefg/koe"); // Test two empty components, 16 and 17 char
    topics.push_back("//1234567890abcdef/1234567890abcdefg/koe/");
    topics.push_back("//1234567890abcdef/1234567890abcdefg/koe//");
    topics.push_back("//1234567890abcdef/1234567890abcdef/");
    topics.push_back("/");
    topics.push_back("");

    for (const std::string &t : topics)
    {
        std::vector<std::string> output = splitTopic(t);
        QCOMPARE(output, splitToVector(t, '/'));
    }
}

void MainTests::test_validUtf8Generic()
{
    char m[16];

    QVERIFY(isValidUtf8Generic(""));
    QVERIFY(isValidUtf8Generic("ƀ"));
    QVERIFY(isValidUtf8Generic("Hello"));

    std::memset(m, 0, 16);
    QVERIFY(!isValidUtf8Generic(std::string(m, 16)));

    QVERIFY(isValidUtf8Generic("Straƀe")); // two byte chars
    QVERIFY(isValidUtf8Generic("StraƀeHelloHelloHelloHelloHelloHello")); // two byte chars
    QVERIFY(isValidUtf8Generic("HelloHelloHelloHelloHelloHelloHelloHelloStraƀeHelloHelloHelloHelloHelloHello")); // two byte chars

    std::memset(m, 0, 16);
    m[0] = 'a';
    m[1] = 13; // is \r
    QVERIFY(!isValidUtf8Generic(std::string(m, 16)));

    const std::string unicode_ballet_shoes("🩰");
    QVERIFY(unicode_ballet_shoes.length() == 4);
    QVERIFY(isValidUtf8Generic(unicode_ballet_shoes));

    const std::string unicode_ballot_box("☐");
    QVERIFY(unicode_ballot_box.length() == 3);
    QVERIFY(isValidUtf8Generic(unicode_ballot_box));

    std::memset(m, 0, 16);
    m[0] = 0b11000001; // Start 2 byte char
    m[1] = 0b00000001; // Next byte doesn't start with 1, which is wrong
    std::string a(m, 2);
    QVERIFY(!isValidUtf8Generic(a));

    std::memset(m, 0, 16);
    m[0] = 0b11100001; // Start 3 byte char
    m[1] = 0b10100001;
    m[2] = 0b00000001; // Next byte doesn't start with 1, which is wrong
    std::string b(m, 3);
    QVERIFY(!isValidUtf8Generic(b));

    std::memset(m, 0, 16);
    m[0] = 0b11110001; // Start 4 byte char
    m[1] = 0b10100001;
    m[2] = 0b10100001;
    m[3] = 0b00000001; // Next byte doesn't start with 1, which is wrong
    std::string c(m, 4);
    QVERIFY(!isValidUtf8Generic(c));

    std::memset(m, 0, 16);
    m[0] = 0b11110001; // Start 4 byte char
    m[1] = 0b10100001;
    m[2] = 0b00100001; // Doesn't start with 1: invalid.
    m[3] = 0b10000001;
    std::string d(m, 4);
    QVERIFY(!isValidUtf8Generic(d));

    // Upper ASCII, invalid
    std::memset(m, 0, 16);
    m[0] = 127;
    std::string e(m, 1);
    QVERIFY(!isValidUtf8Generic(e));
}

#ifndef FMQ_NO_SSE
void MainTests::test_validUtf8Sse()
{
    char m[16];

    QVERIFY(isValidUtf8Sse(""));
    QVERIFY(isValidUtf8Sse("ƀ"));
    QVERIFY(isValidUtf8Sse("Hello"));

    std::memset(m, 0, 16);
    QVERIFY(!isValidUtf8Sse(std::string(m, 16)));

    QVERIFY(isValidUtf8Sse("Straƀe")); // two byte chars
    QVERIFY(isValidUtf8Sse("StraƀeHelloHelloHelloHelloHelloHello")); // two byte chars
    QVERIFY(isValidUtf8Sse("HelloHelloHelloHelloHelloHelloHelloHelloStraƀeHelloHelloHelloHelloHelloHello")); // two byte chars

    QVERIFY(!isValidUtf8Sse("Straƀe#", true));
    QVERIFY(!isValidUtf8Sse("ƀ#", true));
    QVERIFY(!isValidUtf8Sse("#ƀ", true));
    QVERIFY(!isValidUtf8Sse("+", true));
    QVERIFY(!isValidUtf8Sse("🩰+asdfasdfasdf", true));
    QVERIFY(!isValidUtf8Sse("+asdfasdfasdf", true));

    std::memset(m, 0, 16);
    m[0] = 'a';
    m[1] = 13; // is \r
    QVERIFY(!isValidUtf8Sse(std::string(m, 16)));

    const std::string unicode_ballet_shoes("🩰");
    QVERIFY(unicode_ballet_shoes.length() == 4);
    QVERIFY(isValidUtf8Sse(unicode_ballet_shoes));

    const std::string unicode_ballot_box("☐");
    QVERIFY(unicode_ballot_box.length() == 3);
    QVERIFY(isValidUtf8Sse(unicode_ballot_box));

    std::memset(m, 0, 16);
    m[0] = 0b11000001; // Start 2 byte char
    m[1] = 0b00000001; // Next byte doesn't start with 1, which is wrong
    std::string a(m, 2);
    QVERIFY(!isValidUtf8Sse(a));

    std::memset(m, 0, 16);
    m[0] = 0b11100001; // Start 3 byte char
    m[1] = 0b10100001;
    m[2] = 0b00000001; // Next byte doesn't start with 1, which is wrong
    std::string b(m, 3);
    QVERIFY(!isValidUtf8Sse(b));

    std::memset(m, 0, 16);
    m[0] = 0b11110001; // Start 4 byte char
    m[1] = 0b10100001;
    m[2] = 0b10100001;
    m[3] = 0b00000001; // Next byte doesn't start with 1, which is wrong
    std::string c(m, 4);
    QVERIFY(!isValidUtf8Sse(c));

    std::memset(m, 0, 16);
    m[0] = 0b11110001; // Start 4 byte char
    m[1] = 0b10100001;
    m[2] = 0b00100001; // Doesn't start with 1: invalid.
    m[3] = 0b10000001;
    std::string d(m, 4);
    QVERIFY(!isValidUtf8Sse(d));

    // Upper ASCII, invalid
    std::memset(m, 0, 16);
    m[0] = 127;
    std::string e(m, 1);
    QVERIFY(!isValidUtf8Sse(e));
}

/**
 * @brief MainTests::test_utf8_nonchars tests the 66 non-chars in unicode, and a bit around them.
 */
void MainTests::test_utf8_nonchars()
{
    for (int i = 0x80; i < 0x90; i++)
    {
        std::string c;
        c.push_back(0xEF);
        c.push_back(0xB7);
        c.push_back(i);

        QVERIFY(isValidUtf8Generic(c));
        QVERIFY(isValidUtf8Sse(c));
    }

    // The invalid ones
    for (int i = 0x90; i <= 0xAF; i++)
    {
        std::string c;
        c.push_back(0xEF);
        c.push_back(0xB7);
        c.push_back(i);

        QVERIFY(!isValidUtf8Generic(c));
        QVERIFY(!isValidUtf8Sse(c));
    }

    for (int i = 0xB0; i < 0xB5; i++)
    {
        std::string c;
        c.push_back(0xEF);
        c.push_back(0xB7);
        c.push_back(i);

        QVERIFY(isValidUtf8Generic(c));
        QVERIFY(isValidUtf8Sse(c));
    }

    // Now the last two code points of the multilingual planes

    {
        std::string s;
        s.clear(); s.push_back(0xEF); s.push_back(0xBF); s.push_back(0xBE);
        QVERIFY(!isValidUtf8Generic(s));
        QVERIFY(!isValidUtf8Sse(s));

        s.clear(); s.push_back(0xEF); s.push_back(0xBF); s.push_back(0xBF);
        QVERIFY(!isValidUtf8Generic(s));
        QVERIFY(!isValidUtf8Sse(s));

        // Adjacent one that is valid.
        s.clear(); s.push_back(0xEF); s.push_back(0xBF); s.push_back(0xBD);
        QVERIFY(isValidUtf8Generic(s));
        QVERIFY(isValidUtf8Sse(s));
    }

    {
        std::string s;
        s.clear(); s.push_back(0xF0); s.push_back(0x9F); s.push_back(0xBF); s.push_back(0xBE);
        QVERIFY(!isValidUtf8Generic(s));
        QVERIFY(!isValidUtf8Sse(s));

        s.clear(); s.push_back(0xF0); s.push_back(0x9F); s.push_back(0xBF); s.push_back(0xBF);
        QVERIFY(!isValidUtf8Generic(s));
        QVERIFY(!isValidUtf8Sse(s));

        // Adjacent one that is valid.
        s.clear(); s.push_back(0xF0); s.push_back(0x9F); s.push_back(0xBF); s.push_back(0xBD);
        QVERIFY(isValidUtf8Generic(s));
        QVERIFY(isValidUtf8Sse(s));
    }

    // TODO: there are more planes to check, but programming that out means encoding in UTF8.
}

/**
 * @brief MainTests::test_utf8_overlong tests multiple representations of '/' (ASCII 0xAF).
 *
 * U+002F = c0 af
 * U+002F = e0 80 af
 * U+002F = f0 80 80 af
 */
void MainTests::test_utf8_overlong()
{
    {
        std::string two;
        two.push_back(0xc0);
        two.push_back(0xaf);
        QVERIFY(!isValidUtf8Generic(two));
        QVERIFY(!isValidUtf8Sse(two));
    }

    {
        std::string three;
        three.push_back(0xe0);
        three.push_back(0x80);
        three.push_back(0xaf);
        QVERIFY(!isValidUtf8Generic(three));
        QVERIFY(!isValidUtf8Sse(three));
    }

    {
        std::string four;
        four.push_back(0xf0);
        four.push_back(0x80);
        four.push_back(0x80);
        four.push_back(0xaf);
        QVERIFY(!isValidUtf8Generic(four));
        QVERIFY(!isValidUtf8Sse(four));
    }
}

void MainTests::test_utf8_ascii_range_among_multi_byte()
{
    std::string test_me;
    test_me.push_back(0x14);
    test_me.push_back(0xd3);
    test_me.push_back(0xa3);

    const bool b = isValidUtf8Sse(test_me);
    const bool c = isValidUtf8Generic(test_me);

    QVERIFY(b == c);
}

void MainTests::test_utf8_compare_implementation()
{
    // Just something to look at. It prefixes lines with a red cross when the checker returns false. Note that this means you
    // don't see the difference between invalid UTF8 and valid but invalid for MQTT.
    FlashMQTempDir tmpdir;
    std::ofstream outfile(tmpdir.getPath() / "flashmq_utf8_test_result.txt", std::ios::binary);

    int line_count = 0;
    std::ifstream infile("UTF-8-test.txt", std::ios::binary);
    for(std::string line; getline(infile, line ); )
    {
        const bool a = isValidUtf8Generic(line);
        const bool b = isValidUtf8Sse(line);

        QVERIFY(a == b);

        if (a)
            outfile << "\u2705 ";
        else
            outfile << "\u274C ";

        outfile << line << std::endl;

        line_count++;
    }

    QVERIFY(line_count > 40);
}

void MainTests::test_utf8_compare_implementation2()
{
    std::array<char, 128> buf {};
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(3);

    while (std::chrono::steady_clock::now() < limit)
    {
        const size_t random_length = get_random_int<size_t>() % buf.size();
        getrandom(buf.data(), random_length, 0);
        const bool also_check_invalid_publish = static_cast<bool>(get_random_int<int>() % 2);
        const std::string test_me(buf.data(), random_length);

        const bool b = isValidUtf8Sse(test_me, also_check_invalid_publish);
        const bool c = isValidUtf8Generic(test_me, also_check_invalid_publish);

        if (b != c && false)
        {
            std::ofstream f("/tmp/utf8-test-mismatch.dat", std::ios::binary);
            f << test_me;
        }

        QVERIFY(b == c);
    }
}
#endif

void MainTests::testPacketInt16Parse()
{
    std::vector<uint64_t> tests {128, 300, 64, 65550, 32000};

    for (const uint16_t id : tests)
    {
        Publish pub("hallo", "content", 1);
        MqttPacket packet(ProtocolVersion::Mqtt311, pub);
        packet.setPacketId(id);
        packet.pos -= 2;
        uint16_t idParsed = packet.readTwoBytesToUInt16();
        QVERIFY(id == idParsed);
    }
}

void MainTests::testRetainedMessageDB()
{
    try
    {
        std::string longpayload = getSecureRandomString(65537);
        std::string longTopic = formatString("one/two/%s", getSecureRandomString(4000).c_str());

        std::vector<RetainedMessage> messages;
        messages.emplace_back(Publish("one/two/three", "payload", 0));
        messages.emplace_back(Publish("one/two/wer", "payload", 1));
        messages.emplace_back(Publish("one/e/wer", "payload", 1));
        messages.emplace_back(Publish("one/wee/wer", "asdfasdfasdf", 1));
        messages.emplace_back(Publish("one/two/wer", "µsdf", 1));
        messages.emplace_back(Publish("/boe/bah", longpayload, 1));
        messages.emplace_back(Publish("one/two/wer", "paylasdfaoad", 1));
        messages.emplace_back(Publish("one/two/wer", "payload", 1));
        messages.emplace_back(Publish(longTopic, "payload", 1));
        messages.emplace_back(Publish(longTopic, longpayload, 1));
        messages.emplace_back(Publish("one", "µsdf", 1));
        messages.emplace_back(Publish("/boe", longpayload, 1));
        messages.emplace_back(Publish("one", "µsdf", 1));

        int clientidCount = 1;
        int usernameCount = 1;
        for (RetainedMessage &rm : messages)
        {
            rm.publish.client_id = formatString("Clientid__%d", clientidCount++);
            rm.publish.username = formatString("Username__%d", usernameCount++);
        }

        FlashMQTempDir tmpdir;
        auto dbpath = tmpdir.getPath() / "flashmqtests_retained.db";
        RetainedMessagesDB db(dbpath);
        db.openWrite();
        db.saveData(messages);
        db.closeFile();

        RetainedMessagesDB db2(dbpath);
        db2.openRead();
        std::list<RetainedMessage> messagesLoaded = db2.readData();
        db2.closeFile();

        QCOMPARE(messagesLoaded.size(), messages.size());

        auto itOrg = messages.begin();
        auto itLoaded = messagesLoaded.begin();
        while (itOrg != messages.end() && itLoaded != messagesLoaded.end())
        {
            RetainedMessage &one = *itOrg;
            RetainedMessage &two = *itLoaded;

            // Comparing the fields because the RetainedMessage class has an == operator that only looks at topic.
            QCOMPARE(one.publish.topic, two.publish.topic);
            QCOMPARE(one.publish.payload, two.publish.payload);
            QCOMPARE(one.publish.qos, two.publish.qos);

            QVERIFY(!two.publish.client_id.empty());
            QVERIFY(!two.publish.username.empty());
            QCOMPARE(two.publish.client_id, one.publish.client_id);
            QCOMPARE(two.publish.username, one.publish.username);

            itOrg++;
            itLoaded++;
        }
    }
    catch (std::exception &ex)
    {
        QVERIFY2(false, ex.what());
    }
}

void MainTests::testRetainedMessageDBNotPresent()
{
    try
    {
        FlashMQTempDir tmpdir;
        RetainedMessagesDB db2(tmpdir.getPath() / "flashmqtests_asdfasdfasdf.db");
        db2.openRead();
        std::list<RetainedMessage> messagesLoaded = db2.readData();
        db2.closeFile();

        MYCASTCOMPARE(messagesLoaded.size(), 0);

        QVERIFY2(false, "We should have run into an exception.");
    }
    catch (PersistenceFileCantBeOpened &ex)
    {
        QVERIFY(true);
    }
    catch (std::exception &ex)
    {
        QVERIFY2(false, ex.what());
    }
}

void MainTests::testRetainedMessageDBEmptyList()
{
    try
    {
        std::vector<RetainedMessage> messages;
        FlashMQTempDir tmpdir;
        std::string dbpath = tmpdir.getPath() / "flashmqtests_retained.db";

        RetainedMessagesDB db(dbpath);
        db.openWrite();
        db.saveData(messages);
        db.closeFile();

        RetainedMessagesDB db2(dbpath);
        db2.openRead();
        std::list<RetainedMessage> messagesLoaded = db2.readData();
        db2.closeFile();

        MYCASTCOMPARE(messages.size(), messagesLoaded.size());
        MYCASTCOMPARE(messages.size(), 0);
    }
    catch (std::exception &ex)
    {
        QVERIFY2(false, ex.what());
    }
}

void MainTests::testSavingSessions()
{
    try
    {
        Settings settings;
        std::shared_ptr<PluginLoader> pluginLoader = std::make_shared<PluginLoader>();
        std::shared_ptr<SubscriptionStore> store(new SubscriptionStore());
        std::shared_ptr<ThreadData> t(new ThreadData(0, settings, pluginLoader, std::weak_ptr<MainApp>()));

        std::shared_ptr<Client> c1(new Client(ClientType::Normal, -1, t, FmqSsl(), ConnectionProtocol::Mqtt, HaProxyMode::Off, nullptr, settings, false));
        c1->setClientProperties(ProtocolVersion::Mqtt5, "c1", {}, "user1", true, 60);
        store->registerClientAndKickExistingOne(c1, false, 512, 120);
        c1->getSession()->addIncomingQoS2MessageId(2);
        c1->getSession()->addIncomingQoS2MessageId(3);

        std::shared_ptr<Client> c2(new Client(ClientType::Normal, -1, t, FmqSsl(), ConnectionProtocol::Mqtt, HaProxyMode::Off, nullptr, settings, false));
        c2->setClientProperties(ProtocolVersion::Mqtt5, "c2", {}, "user2", true, 60);
        store->registerClientAndKickExistingOne(c2, false, 512, 120);
        c2->getSession()->addOutgoingQoS2MessageId(55);
        c2->getSession()->addOutgoingQoS2MessageId(66);

        const std::string topic1 = "one/two/three";
        std::vector<std::string> subtopics;
        subtopics = splitTopic(topic1);
        store->addSubscription(c1->getSession(), 0, subtopics, 0, true, false, "", 0);

        const std::string topic2 = "four/five/six";
        subtopics = splitTopic(topic2);
        store->addSubscription(c2->getSession(), 0, subtopics, 0, false, true, "", 0);
        store->addSubscription(c1->getSession(), 0, subtopics, 0, false, false, "", 94612);

        const std::string topic3 = "";
        subtopics = splitTopic(topic3);
        store->addSubscription(c2->getSession(), 0, subtopics, 0, false, false, "", 0);

        const std::string topic4 = "#";
        subtopics = splitTopic(topic4);
        store->addSubscription(c2->getSession(), 0, subtopics, 0, false, false, "", 0);

        Publish publish("a/b/c", "Hello Barry", 1);
        publish.client_id = "ClientIdFromFakePublisher";
        publish.username = "UsernameFromFakePublisher";
        publish.setExpireAfter(10);

        usleep(1000000);

        std::shared_ptr<Session> c1ses = c1->getSession();
        c1.reset();
        MqttPacket publishPacket(ProtocolVersion::Mqtt5, publish);
        PublishCopyFactory fac(&publishPacket);
        c1ses->writePacket(fac, 1, false, 6268);

        FlashMQTempDir tmpdir;
        auto dbpath = tmpdir.getPath() / "flashmqtests_sessions.db";

        store->saveSessionsAndSubscriptions(dbpath);

        usleep(1000000);

        std::shared_ptr<SubscriptionStore> store2(new SubscriptionStore());
        store2->loadSessionsAndSubscriptions(dbpath);

        MYCASTCOMPARE(store->sessionsById.size(), 2);
        MYCASTCOMPARE(store2->sessionsById.size(), 2);

        int loadedIdsChecked = 0;

        for (auto &pair : store->sessionsById)
        {
            std::shared_ptr<Session> &ses = pair.second;
            std::shared_ptr<Session> &ses2 = store2->sessionsById[pair.first];
            MutexLocked<Session::QoSData> qos_locked = ses->qos.lock();
            MutexLocked<Session::QoSData> qos_locked2 = ses2->qos.lock();

            QCOMPARE(pair.first, ses2->getClientId());

            QCOMPARE(ses->username, ses2->username);
            QCOMPARE(ses->client_id, ses2->client_id);
            QCOMPARE(qos_locked->incomingQoS2MessageIds, qos_locked2->incomingQoS2MessageIds);
            QCOMPARE(qos_locked->outgoingQoS2MessageIds, qos_locked2->outgoingQoS2MessageIds);
            QCOMPARE(qos_locked->getInternalNextPacketId(), qos_locked2->getInternalNextPacketId());

            // Packet IDs of in-flight QoS 2 flows and queued messages must be marked used after loading.
            for (const uint16_t id : qos_locked2->outgoingQoS2MessageIds)
            {
                QVERIFY(qos_locked2->packetIdInUse(id));
                loadedIdsChecked++;
            }

            for (std::shared_ptr<QueuedPublish> qp = qos_locked2->getQoSQueueTail(); qp; qp = qp->next.lock())
            {
                QVERIFY(qos_locked2->packetIdInUse(qp->getPacketId()));
                loadedIdsChecked++;
            }
        }

        // 55 and 66 for c2, and one queued message for c1.
        MYCASTCOMPARE(loadedIdsChecked, 3);

        std::unordered_map<std::string, std::list<SubscriptionForSerializing>> store1Subscriptions;
        store1Subscriptions = store->getSubscriptions();

        std::unordered_map<std::string, std::list<SubscriptionForSerializing>> store2Subscriptions;
        store2Subscriptions = store2->getSubscriptions();

        MYCASTCOMPARE(store1Subscriptions.size(), 4);
        MYCASTCOMPARE(store2Subscriptions.size(), 4);

        int noLocalCount = 0;
        int retainAsPublishedCount = 0;
        int withSubscriptionIdentifierCount = 0;

        for(auto &pair : store1Subscriptions)
        {
            std::list<SubscriptionForSerializing> &subscList1 = pair.second;
            std::list<SubscriptionForSerializing> &subscList2 = store2Subscriptions[pair.first];

            QCOMPARE(subscList1.size(), subscList2.size());

            // They're not sorted/deterministic, so resorting to this.
            for (SubscriptionForSerializing &one : subscList1)
            {
                int match_count = 0;
                for (SubscriptionForSerializing &two : subscList2)
                {
                    if (one.clientId != two.clientId)
                        continue;
                    match_count++;

                    QCOMPARE(one.clientId, two.clientId);
                    QCOMPARE(one.qos, two.qos);
                    QCOMPARE(one.noLocal, two.noLocal);
                    QCOMPARE(one.retainAsPublished, two.retainAsPublished);
                    QCOMPARE(one.subscriptionidentifier, two.subscriptionidentifier);

                    if (two.noLocal)
                        noLocalCount++;

                    if (two.retainAsPublished)
                        retainAsPublishedCount++;

                    if (two.subscriptionidentifier > 0)
                        withSubscriptionIdentifierCount++;
                }
                FMQ_COMPARE(match_count, 1);

            }

        }

        QVERIFY(noLocalCount > 0);
        QVERIFY(retainAsPublishedCount == 1);
        FMQ_VERIFY(withSubscriptionIdentifierCount == 1);

        std::shared_ptr<Session> loadedSes = store2->sessionsById["c1"];
        MutexLocked<Session::QoSData> qos_loaded_locked = loadedSes->qos.lock();
        std::shared_ptr<QueuedPublish> queuedPublishLoaded = qos_loaded_locked->getQoSQueueTail();

        if (queuedPublishLoaded)
            qos_loaded_locked->eraseQueuedPublish(queuedPublishLoaded->getPacketId());

        QCOMPARE(queuedPublishLoaded->getPublish().topic, "a/b/c");
        QCOMPARE(queuedPublishLoaded->getPublish().payload, "Hello Barry");
        QCOMPARE(queuedPublishLoaded->getPublish().qos, 1);
        QCOMPARE(queuedPublishLoaded->getPublish().client_id, "ClientIdFromFakePublisher");
        QCOMPARE(queuedPublishLoaded->getPublish().username, "UsernameFromFakePublisher");
        QCOMPARE(queuedPublishLoaded->getPublish().expireInfo.value().expiresAfter.count(), 9);
        const auto publish_age = queuedPublishLoaded->getPublish().getAge<std::chrono::milliseconds>().count();
        FMQ_VERIFY(publish_age > 900);
        FMQ_VERIFY(publish_age < 2100);
        QCOMPARE(queuedPublishLoaded->getPublish().subscriptionIdentifierTesting, static_cast<uint32_t>(6268));
    }
    catch (std::exception &ex)
    {
        QVERIFY2(false, ex.what());
    }
}

void MainTests::testParsePacketHelper(const std::string &topic, uint8_t from_qos, bool retain)
{
    Logger::getInstance()->setFlags(LogLevel::None, false, false);

    Settings settings;
    settings.logLevel = LogLevel::Info;
    std::shared_ptr<SubscriptionStore> store(new SubscriptionStore());
    std::shared_ptr<PluginLoader> pluginLoader = std::make_shared<PluginLoader>();
    std::shared_ptr<ThreadData> t(new ThreadData(0, settings, pluginLoader, std::weak_ptr<MainApp>()));

    std::shared_ptr<Client> dummyClient(new Client(ClientType::Normal, -1, t, FmqSsl(), ConnectionProtocol::Mqtt, HaProxyMode::Off, nullptr, settings, false));
    dummyClient->setClientProperties(ProtocolVersion::Mqtt311, "qostestclient", {}, "user1", true, 60);
    store->registerClientAndKickExistingOne(dummyClient, false, 512, 120);

    uint16_t packetid = 66;
    for (int len = 0; len < 150; len++ )
    {
        const uint16_t pack_id = packetid++;

        std::vector<MqttPacket> parsedPackets;

        const std::string payloadOne = getSecureRandomString(len);
        Publish pubOne(topic, payloadOne, from_qos);
        pubOne.retain = retain;
        MqttPacket stagingPacketOne(ProtocolVersion::Mqtt311, pubOne);
        if (from_qos > 0)
            stagingPacketOne.setPacketId(pack_id);
        CirBuf stagingBufOne(1024);
        stagingPacketOne.readIntoBuf(stagingBufOne);

        MqttPacket::bufferToMqttPackets(stagingBufOne, parsedPackets, dummyClient);
        QVERIFY(parsedPackets.size() == 1);
        MqttPacket parsedPacketOne = std::move(parsedPackets.front());
        parsedPacketOne.parsePublishData(dummyClient);
        if (retain) // A normal handled packet always has retain=0, so I force setting it here.
            parsedPacketOne.setRetain(true);

        QCOMPARE(stagingPacketOne.getTopic(), parsedPacketOne.getTopic());
        QCOMPARE(stagingPacketOne.getPayloadCopy(), parsedPacketOne.getPayloadCopy());
        QCOMPARE(stagingPacketOne.getRetain(), parsedPacketOne.getRetain());
        QCOMPARE(stagingPacketOne.getQos(), parsedPacketOne.getQos());
        QCOMPARE(stagingPacketOne.first_byte, parsedPacketOne.first_byte);
    }
}

/**
 * @brief MainTests::testCopyPacket tests the actual bytes of a published packet that would be written to a client.
 */
void MainTests::testParsePacket()
{
    for (int retain = 0; retain < 2; retain++)
    {
        testParsePacketHelper("John/McLane", 0, retain);
        testParsePacketHelper("Ben/Sisko", 1, retain);
        testParsePacketHelper("Rebecca/Bunch", 2, retain);

        testParsePacketHelper("Buffy/Slayer", 1, retain);
        testParsePacketHelper("Sarah/Connor", 2, retain);
        testParsePacketHelper("Susan/Mayer", 2, retain);
    }
}

/**
 * @brief MainTests::testbufferToMqttPacketsFuzz perform a quick fuzz on parsing MQTT packets.
 *
 * There was some chatter about this function maybe crashing, so this test was added. Nothing
 * could be reproduced, not even when running for hours.
 */
void MainTests::testbufferToMqttPacketsFuzz()
{
    Logger::getInstance()->setFlags(LogLevel::None, false, false);

    Settings settings;
    settings.logLevel = LogLevel::Info;
    std::shared_ptr<SubscriptionStore> store(new SubscriptionStore());
    std::shared_ptr<PluginLoader> pluginLoader = std::make_shared<PluginLoader>();
    std::shared_ptr<ThreadData> t(new ThreadData(0, settings, pluginLoader, std::weak_ptr<MainApp>()));

    settings.maxPacketSize = 32768;

    std::shared_ptr<Client> dummyClient(new Client(ClientType::Normal, -1, t, FmqSsl(), ConnectionProtocol::Mqtt, HaProxyMode::Off, nullptr, settings, false));
    dummyClient->setClientProperties(ProtocolVersion::Mqtt311, "dummy", {}, "user1", true, 60);
    store->registerClientAndKickExistingOne(dummyClient, false, 512, 120);

    // To avoid the restriction on packet size for unauthenticated clients.
    dummyClient->setAuthenticated(true);

    // To avoid writing random MQTT headers that happen to say 'packet is 100 MB big' and will result in the parser
    // thinking we are supposed to get more bytes, which will make it get stuck.
    const ssize_t len = settings.maxPacketSize * 2;

    std::vector<uint8_t> randombuf(len);

    CirBuf stagingBuf(len);

    size_t protocol_error_count = 0;
    size_t parsed_packet_count = 0;

    const auto then = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    for (auto now = std::chrono::steady_clock::now(); now < then; now = std::chrono::steady_clock::now())
    {
        if (getrandom(randombuf.data(), len, 0) != len)
            throw std::runtime_error("Random error");

        std::vector<MqttPacket> parsedPackets;
        stagingBuf.ensureFreeSpace(len);
        stagingBuf.write(randombuf.data(), len);

        try
        {
            MqttPacket::bufferToMqttPackets(stagingBuf, parsedPackets, dummyClient);
            parsed_packet_count += parsedPackets.size();
            FMQ_VERIFY(true);
        }
        catch (ProtocolError&)
        {
            stagingBuf.reset();
            protocol_error_count++;
            FMQ_VERIFY(true);
        }
        catch (std::exception&)
        {
            FMQ_VERIFY(false);
        }
    }

    std::cout << std::endl << "Flash-fuzzing bufferToMqttPackets done. Parsed packets: "
              << parsed_packet_count << ". Protocol errors: " << protocol_error_count << std::endl;
}

void testDowngradeQoSOnSubscribeHelper(const uint8_t pub_qos, const uint8_t sub_qos)
{
    std::vector<ProtocolVersion> protocols {ProtocolVersion::Mqtt31, ProtocolVersion::Mqtt311, ProtocolVersion::Mqtt5};

    for (const ProtocolVersion senderVersion : protocols)
    {
        for (const ProtocolVersion receiverVersion : protocols)
        {
            FlashMQTestClient sender;
            FlashMQTestClient receiver;

            sender.start();
            receiver.start();

            const std::string topic("Star/Trek");
            const std::string payload("Captain Kirk");

            sender.connectClient(senderVersion);
            receiver.connectClient(receiverVersion);

            receiver.subscribe(topic, sub_qos);
            sender.publish(topic, payload, pub_qos);

            receiver.waitForMessageCount(1);

            auto ro = receiver.receivedObjects.lock();

            MYCASTCOMPARE(ro->receivedPublishes.size(), 1);
            MqttPacket &recv = ro->receivedPublishes.front();

            const uint8_t expected_qos = std::min<const uint8_t>(pub_qos, sub_qos);
            QVERIFY2(recv.getQos() == expected_qos, formatString("Failure: received QoS is %d. Published is %d. Subscribed as %d. Expected QoS is %d",
                                                                 recv.getQos(), pub_qos, sub_qos, expected_qos).c_str());
            QVERIFY(recv.getTopic() == topic);
            QVERIFY(recv.getPayloadCopy() == payload);
        }
    }
}

void MainTests::testDowngradeQoSOnSubscribeQos2to2()
{
    testDowngradeQoSOnSubscribeHelper(2, 2);
}

void MainTests::testDowngradeQoSOnSubscribeQos2to1()
{
    testDowngradeQoSOnSubscribeHelper(2, 1);
}

void MainTests::testDowngradeQoSOnSubscribeQos2to0()
{
    testDowngradeQoSOnSubscribeHelper(2, 0);
}

void MainTests::testDowngradeQoSOnSubscribeQos1to1()
{
    testDowngradeQoSOnSubscribeHelper(1, 1);
}

void MainTests::testDowngradeQoSOnSubscribeQos1to0()
{
    testDowngradeQoSOnSubscribeHelper(1, 0);
}

void MainTests::testDowngradeQoSOnSubscribeQos0to0()
{
    testDowngradeQoSOnSubscribeHelper(0, 0);
}

/**
 * @brief MainTests::testNotMessingUpQosLevels was divised because we optimize by preventing packet copies. This entails changing the vector of the original
 * incoming packet, resulting in possibly changing values like QoS levels for later subscribers.
 */
void MainTests::testNotMessingUpQosLevels()
{
    const std::string topic = "HK7c1MFu6kdT69fWY";
    const std::string payload = "M4XK2LZ2Smaazba8RobZOgoe6CENxCll";

    std::list<ProtocolVersion> senderVersions {ProtocolVersion::Mqtt31, ProtocolVersion::Mqtt311, ProtocolVersion::Mqtt5};
    std::list<ProtocolVersion> receiverVersions {ProtocolVersion::Mqtt31, ProtocolVersion::Mqtt311, ProtocolVersion::Mqtt5};

    for (ProtocolVersion senderVersion : senderVersions)
    {
        for (ProtocolVersion receiverVersion : receiverVersions)
        {

            FlashMQTestClient testContextSender;
            FlashMQTestClient testContextReceiver1;
            FlashMQTestClient testContextReceiver2;
            FlashMQTestClient testContextReceiver3;
            FlashMQTestClient testContextReceiver4;
            FlashMQTestClient testContextReceiver5;
            FlashMQTestClient testContextReceiverMqtt3;
            FlashMQTestClient testContextReceiverMqtt5;

            testContextReceiver1.start();
            testContextReceiver1.connectClient(receiverVersion);
            testContextReceiver1.subscribe(topic, 0);

            testContextReceiver2.start();
            testContextReceiver2.connectClient(receiverVersion);
            testContextReceiver2.subscribe(topic, 1);

            testContextReceiver3.start();
            testContextReceiver3.connectClient(receiverVersion);
            testContextReceiver3.subscribe(topic, 2);

            testContextReceiver4.start();
            testContextReceiver4.connectClient(receiverVersion);
            testContextReceiver4.subscribe(topic, 1);

            testContextReceiver5.start();
            testContextReceiver5.connectClient(receiverVersion);
            testContextReceiver5.subscribe(topic, 0);

            testContextReceiverMqtt3.start();
            testContextReceiverMqtt3.connectClient(ProtocolVersion::Mqtt311);
            testContextReceiverMqtt3.subscribe(topic, 0);

            testContextReceiverMqtt5.start();
            testContextReceiverMqtt5.connectClient(ProtocolVersion::Mqtt5);
            testContextReceiverMqtt5.subscribe(topic, 0);

            testContextSender.start();
            testContextSender.connectClient(senderVersion);
            testContextSender.publish(topic, payload, 2);

            testContextReceiver1.waitForMessageCount(1);
            testContextReceiver2.waitForMessageCount(1);
            testContextReceiver3.waitForMessageCount(1);
            testContextReceiver4.waitForMessageCount(1);
            testContextReceiver5.waitForMessageCount(1);

            auto testContextReceiver1_ro = testContextReceiver1.receivedObjects.lock();
            auto testContextReceiver2_ro = testContextReceiver2.receivedObjects.lock();
            auto testContextReceiver3_ro = testContextReceiver3.receivedObjects.lock();
            auto testContextReceiver4_ro = testContextReceiver4.receivedObjects.lock();
            auto testContextReceiver5_ro = testContextReceiver5.receivedObjects.lock();
            auto testContextReceiverMqtt3_ro = testContextReceiverMqtt3.receivedObjects.lock();
            auto testContextReceiverMqtt5_ro = testContextReceiverMqtt5.receivedObjects.lock();

            MYCASTCOMPARE(testContextReceiver1_ro->receivedPublishes.size(), 1);
            MYCASTCOMPARE(testContextReceiver2_ro->receivedPublishes.size(), 1);
            MYCASTCOMPARE(testContextReceiver3_ro->receivedPublishes.size(), 1);
            MYCASTCOMPARE(testContextReceiver4_ro->receivedPublishes.size(), 1);
            MYCASTCOMPARE(testContextReceiver5_ro->receivedPublishes.size(), 1);
            MYCASTCOMPARE(testContextReceiverMqtt3_ro->receivedPublishes.size(), 1);
            MYCASTCOMPARE(testContextReceiverMqtt5_ro->receivedPublishes.size(), 1);

            QCOMPARE(testContextReceiver1_ro->receivedPublishes.front().getQos(), 0);
            QCOMPARE(testContextReceiver2_ro->receivedPublishes.front().getQos(), 1);
            QCOMPARE(testContextReceiver3_ro->receivedPublishes.front().getQos(), 2);
            QCOMPARE(testContextReceiver4_ro->receivedPublishes.front().getQos(), 1);
            QCOMPARE(testContextReceiver5_ro->receivedPublishes.front().getQos(), 0);
            QCOMPARE(testContextReceiverMqtt3_ro->receivedPublishes.front().getQos(), 0);
            QCOMPARE(testContextReceiverMqtt5_ro->receivedPublishes.front().getQos(), 0);

            QCOMPARE(testContextReceiver1_ro->receivedPublishes.front().getPayloadCopy(), payload);
            QCOMPARE(testContextReceiver2_ro->receivedPublishes.front().getPayloadCopy(), payload);
            QCOMPARE(testContextReceiver3_ro->receivedPublishes.front().getPayloadCopy(), payload);
            QCOMPARE(testContextReceiver4_ro->receivedPublishes.front().getPayloadCopy(), payload);
            QCOMPARE(testContextReceiver5_ro->receivedPublishes.front().getPayloadCopy(), payload);
            QCOMPARE(testContextReceiverMqtt3_ro->receivedPublishes.front().getPayloadCopy(), payload);
            QCOMPARE(testContextReceiverMqtt5_ro->receivedPublishes.front().getPayloadCopy(), payload);

            QCOMPARE(testContextReceiver2_ro->receivedPublishes.front().getPacketId(), 1);
            QCOMPARE(testContextReceiver3_ro->receivedPublishes.front().getPacketId(), 1);
            QCOMPARE(testContextReceiver4_ro->receivedPublishes.front().getPacketId(), 1);
        }
    }
}

void MainTests::testUnSubscribe()
{
    FlashMQTestClient sender;
    FlashMQTestClient receiver;

    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt311);

    receiver.start();
    receiver.connectClient(ProtocolVersion::Mqtt311);

    receiver.subscribe("Rebecca/Bunch", 2);
    receiver.subscribe("Josh/Chan", 1);
    receiver.subscribe("White/Josh", 1);

    sender.publish("Rebecca/Bunch", "Bunch here", 2);
    sender.publish("White/Josh", "Anteater", 2);
    sender.publish("Josh/Chan", "Human flip-flop", 2);

    receiver.waitForMessageCount(3);

    {
        auto ro = receiver.receivedObjects.lock();

        QVERIFY(std::any_of(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [](const MqttPacket &pack) {
            return pack.getPayloadCopy() == "Bunch here" && pack.getTopic() == "Rebecca/Bunch";
        }));

        QVERIFY(std::any_of(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [](const MqttPacket &pack) {
            return pack.getPayloadCopy() == "Anteater" && pack.getTopic() == "White/Josh";
        }));

        QVERIFY(std::any_of(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [](const MqttPacket &pack) {
            return pack.getPayloadCopy() == "Human flip-flop" && pack.getTopic() == "Josh/Chan";
        }));

        MYCASTCOMPARE(ro->receivedPublishes.size(), 3);
    }

    receiver.clearReceivedLists();

    receiver.unsubscribe("Josh/Chan");

    sender.publish("Rebecca/Bunch", "Bunch here", 2);
    sender.publish("White/Josh", "Anteater", 2);
    sender.publish("Josh/Chan", "Human flip-flop", 2);

    receiver.waitForMessageCount(2);

    {
        auto ro = receiver.receivedObjects.lock();

        MYCASTCOMPARE(ro->receivedPublishes.size(), 2);

        QVERIFY(std::any_of(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [](const MqttPacket &pack) {
            return pack.getPayloadCopy() == "Bunch here" && pack.getTopic() == "Rebecca/Bunch";
        }));

        QVERIFY(std::any_of(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [](const MqttPacket &pack) {
            return pack.getPayloadCopy() == "Anteater" && pack.getTopic() == "White/Josh";
        }));
    }
}

void MainTests::testUnsubscribeNonExistingWildcard()
{
    FlashMQTestClient sender;

    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt311);

    sender.unsubscribe("#");

    FMQ_VERIFY(true); // I just wanted to test asserts in the code
}

/**
 * @brief MainTests::testBasicsWithFlashMQTestClient was used to develop FlashMQTestClient.
 */
void MainTests::testBasicsWithFlashMQTestClient()
{
    FlashMQTestClient client;
    client.start();
    client.connectClient(ProtocolVersion::Mqtt311);

    {
        auto ro = client.receivedObjects.lock();
        MqttPacket &connAckPack = ro->receivedPackets.at(0);
        QVERIFY(connAckPack.packetType == PacketType::CONNACK);
    }

    {
        client.subscribe("a/b", 1);
        auto ro = client.receivedObjects.lock();

        MqttPacket &subAck = ro->receivedPackets.at(0);
        SubAckData subAckData = subAck.parseSubAckData();

        QVERIFY(subAckData.subAckCodes.size() == 1);
        QVERIFY(subAckData.subAckCodes.front() == 1);
    }

    {
        client.subscribe("c/d", 2);
        auto ro = client.receivedObjects.lock();

        MqttPacket &subAck = ro->receivedPackets.at(0);
        SubAckData subAckData = subAck.parseSubAckData();

        QVERIFY(subAckData.subAckCodes.size() == 1);
        QVERIFY(subAckData.subAckCodes.front() == 2);
    }

    client.clearReceivedLists();

    FlashMQTestClient publisher;
    publisher.start();
    publisher.connectClient(ProtocolVersion::Mqtt5);

    {
        publisher.publish("a/b", "wave", 2);

        client.waitForMessageCount(1);
        auto ro = client.receivedObjects.lock();
        MqttPacket &p = ro->receivedPublishes.at(0);

        QCOMPARE(p.getPublishData().topic, "a/b");
        QCOMPARE(p.getPayloadCopy(), "wave");
        QCOMPARE(p.getPublishData().qos, 1);
        QVERIFY(p.getPacketId() > 0);
        QVERIFY(p.protocolVersion == ProtocolVersion::Mqtt311);
    }

    client.clearReceivedLists();

    {
        publisher.publish("c/d", "asdfasdfasdf", 2);

        client.waitForMessageCount(1);
        auto ro = client.receivedObjects.lock();

        MqttPacket &p = ro->receivedPublishes.back();

        MYCASTCOMPARE(ro->receivedPublishes.size(), 1);

        QCOMPARE(p.getPublishData().topic, "c/d");
        QCOMPARE(p.getPayloadCopy(), "asdfasdfasdf");
        QCOMPARE(p.getPublishData().qos, 2);
        QVERIFY(p.getPacketId() > 1); // It's the same client, so it should not re-use packet id 1
        QVERIFY(p.protocolVersion == ProtocolVersion::Mqtt311);
    }


}

void MainTests::testDontRemoveSessionGivenToNewClientWithSameId()
{
    FlashMQTestClient receiver;
    receiver.start();
    receiver.connectClient(ProtocolVersion::Mqtt311, true, 60, [] (Connect &c) {
        c.clientid = "Sandra-nonrandom";
    });
    receiver.subscribe("just/a/path", 0);

    FlashMQTestClient sender;
    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt5);

    {
        Publish pub("just/a/path", "AAAAA", 0);
        pub.topicAlias = 1;
        sender.publish(pub);
    }

    {
        receiver.waitForMessageCount(1);
        auto ro = receiver.receivedObjects.lock();

        const MqttPacket &pack1 = ro->receivedPublishes.at(0);

        QCOMPARE(pack1.getTopic(), "just/a/path");
        QCOMPARE(pack1.getPayloadCopy(), "AAAAA");
    }

    FlashMQTestClient receiver2;
    receiver2.start();
    receiver2.connectClient(ProtocolVersion::Mqtt311, true, 60, [] (Connect &c) {
        c.clientid = "Sandra-nonrandom";
    });
    receiver2.subscribe("just/a/path", 0);

    {
        Publish pub("just/a/path", "AAAAA", 0);
        pub.topicAlias = 1;
        sender.publish(pub);
    }

    {
        try
        {
            receiver2.waitForMessageCount(1);
        }
        catch(std::exception &ex)
        {
            QFAIL("The second subscriber did not get the message, so the subscription failed.");
        }

        auto ro = receiver2.receivedObjects.lock();
        const MqttPacket &pack1 = ro->receivedPublishes.at(0);

        QCOMPARE(pack1.getTopic(), "just/a/path");
        QCOMPARE(pack1.getPayloadCopy(), "AAAAA");
    }

}

void MainTests::testKeepSubscriptionOnKickingOutExistingClientWithCleanSessionFalse()
{
    FlashMQTestClient receiver;
    receiver.start();
    receiver.connectClient(ProtocolVersion::Mqtt311, false, 60, [] (Connect &c) {
        c.clientid = "Carl-nonrandom";
    });
    receiver.subscribe("just/a/path", 0);

    FlashMQTestClient sender;
    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt5);

    FlashMQTestClient receiver2;
    receiver2.start();
    receiver2.connectClient(ProtocolVersion::Mqtt311, false, 60, [] (Connect &c) {
        c.clientid = "Carl-nonrandom";
    });

    {
        Publish pub("just/a/path", "AAAAA", 0);
        pub.topicAlias = 1;
        sender.publish(pub);
    }

    {
        try
        {
            receiver2.waitForMessageCount(1);
        }
        catch(std::exception &ex)
        {
            QFAIL("The second subscriber did not get the message, so the subscription failed.");
        }

        auto ro = receiver2.receivedObjects.lock();
        const MqttPacket &pack1 = ro->receivedPublishes.at(0);

        QCOMPARE(pack1.getTopic(), "just/a/path");
        QCOMPARE(pack1.getPayloadCopy(), "AAAAA");
    }
}

void MainTests::testPickUpSessionWithSubscriptionsAfterDisconnect()
{
    FlashMQTestClient receiver;
    receiver.start();
    receiver.connectClient(ProtocolVersion::Mqtt311, false, 60, [] (Connect &c) {
        c.clientid = "Hungus-nonrandom";
    });
    receiver.subscribe("just/a/path", 0);
    receiver.disconnect(ReasonCodes::Success);

    usleep(50000);

    FlashMQTestClient sender;
    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt5);

    FlashMQTestClient receiver2;
    receiver2.start();
    receiver2.connectClient(ProtocolVersion::Mqtt311, false, 60, [] (Connect &c) {
        c.clientid = "Hungus-nonrandom";
    });

    {
        Publish pub("just/a/path", "AAAAAB", 0);
        pub.topicAlias = 1;
        sender.publish(pub);
    }

    {
        try
        {
            receiver2.waitForMessageCount(1);
        }
        catch(std::exception &ex)
        {
            QFAIL("The second subscriber did not get the message, so the subscription failed.");
        }

        auto ro = receiver2.receivedObjects.lock();
        const MqttPacket &pack1 = ro->receivedPublishes.at(0);

        QCOMPARE(pack1.getTopic(), "just/a/path");
        QCOMPARE(pack1.getPayloadCopy(), "AAAAAB");
    }
}

void MainTests::testIncomingTopicAlias()
{
    FlashMQTestClient receiver;
    receiver.start();
    receiver.connectClient(ProtocolVersion::Mqtt5);

    receiver.subscribe("just/a/path", 0);

    FlashMQTestClient sender;
    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt5);

    {
        Publish pub("just/a/path", "AAAAA", 0);
        pub.topicAlias = 1;
        sender.publish(pub);
    }

    {
        Publish pub2("", "BBBBB", 0);
        pub2.topicAlias = 1;
        sender.publish(pub2);
    }

    receiver.waitForMessageCount(2);
    auto ro = receiver.receivedObjects.lock();

    const MqttPacket &pack1 = ro->receivedPublishes.at(0);
    const MqttPacket &pack2 = ro->receivedPublishes.at(1);

    QCOMPARE(pack1.getTopic(), "just/a/path");
    QCOMPARE(pack1.getPayloadCopy(), "AAAAA");

    QCOMPARE(pack2.getTopic(), "just/a/path");
    QCOMPARE(pack2.getPayloadCopy(), "BBBBB");
}

void MainTests::testOutgoingTopicAlias()
{
    FlashMQTestClient receiver1;
    receiver1.start();
    receiver1.connectClient(ProtocolVersion::Mqtt5, true, 300, [](Connect &connect){
        connect.maxIncomingTopicAliasValue = 10;
    });
    receiver1.subscribe("don't/be/a/laywer", 0);

    FlashMQTestClient receiver2;
    receiver2.start();
    receiver2.connectClient(ProtocolVersion::Mqtt5);
    receiver2.subscribe("don't/be/a/laywer", 0);

    FlashMQTestClient sender;
    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt311);

    sender.publish("don't/be/a/laywer", "ABCDEF", 0);
    sender.publish("don't/be/a/laywer", "ABCDEF", 0);

    receiver1.waitForMessageCount(2);
    receiver2.waitForMessageCount(2);

    {
        auto ro = receiver1.receivedObjects.lock();
        const MqttPacket &fullPacket = ro->receivedPublishes.at(0);
        QCOMPARE(fullPacket.getTopic(), "don't/be/a/laywer");
        QCOMPARE(fullPacket.getPayloadCopy(), "ABCDEF");
        MYCASTCOMPARE(fullPacket.bites.size(), 31);
        std::string arrayContent(fullPacket.bites.data(), fullPacket.bites.size());
        QVERIFY(strContains(arrayContent, "don't/be/a/laywer"));
    }

    {
        auto ro = receiver1.receivedObjects.lock();
        const MqttPacket &shorterPacket = ro->receivedPublishes.at(1);
        QCOMPARE(shorterPacket.getTopic(), "don't/be/a/laywer");
        QCOMPARE(shorterPacket.getPayloadCopy(), "ABCDEF");
        MYCASTCOMPARE(shorterPacket.bites.size(), 14);
        std::string arrayContent(shorterPacket.bites.data(), shorterPacket.bites.size());
        QVERIFY(!strContains(arrayContent, "don't/be/a/laywer"));
    }

    {
        auto ro = receiver2.receivedObjects.lock();

        MYCASTCOMPARE(ro->receivedPublishes.size(), 2);

        std::for_each(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [](MqttPacket &packet) {
            QCOMPARE(packet.getTopic(), "don't/be/a/laywer");
            QCOMPARE(packet.getPayloadCopy(), "ABCDEF");
            MYCASTCOMPARE(packet.bites.size(), 28); // That's 3 less than the other one, because the alias id is not there.
        });
    }
}

void MainTests::testOutgoingTopicAliasBeyondMax()
{
    FlashMQTestClient receiver1;
    receiver1.start();
    receiver1.connectClient(ProtocolVersion::Mqtt5, true, 300, [](Connect &connect){
        connect.maxIncomingTopicAliasValue = 5;
    });
    receiver1.subscribe("+/bottles/of/beer/on/the/wall/take/one/down/pass/it/around", 0);

    FlashMQTestClient sender;
    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt311);

    // Set all the aliases with first publishes.
    for (int i = 0; i < 7; i++)
    {
        sender.publish(std::to_string(i) + "/bottles/of/beer/on/the/wall/take/one/down/pass/it/around", "ABCDEF", 0);
    }

    receiver1.waitForMessageCount(7);

    {
        auto ro = receiver1.receivedObjects.lock();
        for (int i = 0; i < 7; i++)
        {
            auto &packet = ro->receivedPublishes.at(i);
            FMQ_COMPARE(packet.getTopic(), std::to_string(i) + "/bottles/of/beer/on/the/wall/take/one/down/pass/it/around");
            size_t expected_size = i < 5 ? 72 : 69; // The ones with a topic alias in them are slightly bigger.
            FMQ_COMPARE(packet.bites.size(), expected_size);
        }
    }

    receiver1.clearReceivedLists();

    // Now again, which means the aliases should be used for the known topics.
    for (int i = 0; i < 7; i++)
    {
        sender.publish(std::to_string(i) + "/bottles/of/beer/on/the/wall/take/one/down/pass/it/around", "ABCDEF", 0);
    }

    receiver1.waitForMessageCount(7);

    {
        auto ro = receiver1.receivedObjects.lock();

        // Now the first give should be smaller, and the last two normal (no topic alias property and the topic string included).
        for (int i = 0; i < 7; i++)
        {
            auto &packet = ro->receivedPublishes.at(i);
            FMQ_COMPARE(packet.getTopic(), std::to_string(i) + "/bottles/of/beer/on/the/wall/take/one/down/pass/it/around");
            size_t expected_size = i < 5 ? 14 : 69;
            FMQ_COMPARE(packet.bites.size(), expected_size);
        }
    }

}

void MainTests::testOutgoingTopicAliasStoredPublishes()
{
    std::unique_ptr<FlashMQTestClient> sender = std::make_unique<FlashMQTestClient>();
    sender->start();
    std::shared_ptr<WillPublish> will = std::make_shared<WillPublish>();
    will->topic = "last/dance/long/long";
    will->payload = "will payload";
    sender->setWill(will);
    sender->connectClient(ProtocolVersion::Mqtt5);

    FlashMQTestClient receiver1;
    receiver1.start();
    receiver1.connectClient(ProtocolVersion::Mqtt5, true, 300, [](Connect &connect){
        connect.maxIncomingTopicAliasValue = 10;
    });
    receiver1.subscribe("last/dance/#", 0);

    FlashMQTestClient sender2;
    sender2.start();
    sender2.connectClient(ProtocolVersion::Mqtt5);

    // Establish the first time use of the topic for the alias.
    sender2.publish("last/dance/long/long", "normal payload", 0);

    receiver1.waitForMessageCount(1);

    {
        auto ro = receiver1.receivedObjects.lock();
        QCOMPARE(ro->receivedPublishes.front().getPayloadCopy(), "normal payload");
        MYCASTCOMPARE(ro->receivedPublishes.front().bites.size(), 42);
    }

    receiver1.clearReceivedLists();

    // This will send a will, which should re-use the alias.
    sender.reset();

    receiver1.waitForMessageCount(1);

    {
        auto ro = receiver1.receivedObjects.lock();
        QCOMPARE(ro->receivedPublishes.front().getPayloadCopy(), "will payload");
        QVERIFY(ro->receivedPublishes.front().bites.size() < 35);
    }
}

void MainTests::testReceivingRetainedMessageWithQoS()
{
    int testCount = 0;

    for (uint8_t sendQos = 0; sendQos < 3; sendQos++)
    {
        for (uint8_t subscribeQos = 0; subscribeQos < 3; subscribeQos++)
        {
            testCount++;

            FlashMQTestClient sender;
            sender.start();

            const std::string payload = "We are testing";

            sender.connectClient(ProtocolVersion::Mqtt311);

            Publish p1("topic1/FOOBAR", payload, sendQos);
            p1.retain = true;
            sender.publish(p1);

            FlashMQTestClient receiver;
            receiver.start();
            receiver.connectClient(ProtocolVersion::Mqtt5);

            receiver.subscribe("+/+", subscribeQos);

            receiver.waitForMessageCount(1);

            const uint8_t expQos = std::min<uint8_t>(sendQos, subscribeQos);

            auto ro = receiver.receivedObjects.lock();

            MYCASTCOMPARE(ro->receivedPublishes.size(), 1);
            MYCASTCOMPARE(ro->receivedPublishes.front().getQos(), expQos);
            MYCASTCOMPARE(ro->receivedPublishes.front().getTopic(), "topic1/FOOBAR");
            MYCASTCOMPARE(ro->receivedPublishes.front().getPayloadCopy(), payload);
            MYCASTCOMPARE(ro->receivedPublishes.front().getRetain(), true);
        }
    }

    MYCASTCOMPARE(9, testCount);
}

void MainTests::testQosDowngradeOnOfflineClients()
{
    int testCount = 0;

    std::vector<std::string> subscribePaths {"topic1/FOOBAR", "+/+", "#"};

    for (uint8_t sendQos = 1; sendQos < 3; sendQos++)
    {
        for (uint8_t subscribeQos = 1; subscribeQos < 3; subscribeQos++)
        {
            for (const std::string &subscribePath : subscribePaths)
            {
                testCount++;

                // First start with clean_start to reset the session.
                std::unique_ptr<FlashMQTestClient> receiver = std::make_unique<FlashMQTestClient>();
                receiver->start();
                receiver->connectClient(ProtocolVersion::Mqtt5, true, 600, [](Connect &connect) {
                    connect.clientid = "TheReceiver";
                });
                receiver->subscribe(subscribePath, subscribeQos);
                receiver->disconnect(ReasonCodes::Success);
                receiver.reset();

                const std::string payload = "We are testing";

                FlashMQTestClient sender;
                sender.start();
                sender.connectClient(ProtocolVersion::Mqtt311);

                Publish p1("topic1/FOOBAR", payload, sendQos);

                for (int i = 0; i < 10; i++)
                {
                    sender.publish(p1);
                }

                // Now we connect again, and we should now pick up the existing session.
                receiver = std::make_unique<FlashMQTestClient>();
                receiver->start();
                receiver->connectClient(ProtocolVersion::Mqtt5, false, 600, [](Connect &connect) {
                    connect.clientid = "TheReceiver";
                });

                receiver->waitForMessageCount(10);

                const uint8_t expQos = std::min<uint8_t>(sendQos, subscribeQos);

                {
                    auto ro = receiver->receivedObjects.lock();

                    MYCASTCOMPARE(ro->receivedPublishes.size(), 10);

                    QVERIFY(std::all_of(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [&](MqttPacket &pack) { return pack.getQos() == expQos;}));
                    QVERIFY(std::all_of(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [&](MqttPacket &pack) { return pack.getTopic() == "topic1/FOOBAR";}));
                    QVERIFY(std::all_of(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [&](MqttPacket &pack) { return pack.getPayloadCopy() == payload;}));
                }

                receiver.reset();

                // Now we connect again, and we should get nothing
                receiver = std::make_unique<FlashMQTestClient>();
                receiver->start();
                receiver->connectClient(ProtocolVersion::Mqtt5, false, 600, [](Connect &connect) {
                    connect.clientid = "TheReceiver";
                });

                usleep(100000);

                auto ro = receiver->receivedObjects.lock();
                QVERIFY(ro->receivedPublishes.empty());
            }
        }
    }

    MYCASTCOMPARE(12, testCount);
}

/**
 * Publishes queued for an offline client that are too big for the Maximum Packet Size the client reconnects with, must be
 * discarded [MQTT-3.1.2-25], and not delivered on a later connection without that limit. Their receive-maximum quota must
 * also be returned, otherwise later publishes are dropped.
 *
 * See https://github.com/halfgaar/FlashMQ/issues/195
 */
void MainTests::testQueuedPublishBiggerThanMaxPacketSizeIsDropped()
{
    const std::string topic = "maxpacketsize/offline";
    const std::string big_payload(400, 'B');
    const uint16_t receive_max = 3;

    std::unique_ptr<FlashMQTestClient> receiver = std::make_unique<FlashMQTestClient>();
    receiver->start();
    receiver->connectClient(ProtocolVersion::Mqtt5, true, 600, [&](Connect &connect) {
        connect.clientid = "TheReceiver";
        connect.receiveMax = receive_max;
    });
    receiver->subscribe(topic, 1);
    receiver->disconnect(ReasonCodes::Success);
    receiver.reset();

    FlashMQTestClient sender;
    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt5);

    // Fill the entire receive maximum with packets that will be too big, so leaked quota would block everything after.
    for (int i = 0; i < receive_max; i++)
        sender.publish(topic, big_payload, 1);

    receiver = std::make_unique<FlashMQTestClient>();
    receiver->start();
    receiver->connectClient(ProtocolVersion::Mqtt5, false, 600, [&](Connect &connect) {
        connect.clientid = "TheReceiver";
        connect.receiveMax = receive_max;
        connect.maxPacketSize = 120;
    });

    usleep(250000);

    {
        auto ro = receiver->receivedObjects.lock();
        QVERIFY(ro->receivedPublishes.empty());
    }

    // The quota of the dropped packets must be available again.
    for (int i = 0; i < receive_max; i++)
        sender.publish(topic, "online", 1);

    receiver->waitForMessageCount(receive_max);

    {
        auto ro = receiver->receivedObjects.lock();
        MYCASTCOMPARE(ro->receivedPublishes.size(), receive_max);
        QVERIFY(std::all_of(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [](MqttPacket &pack) { return pack.getPayloadCopy() == "online";}));
    }

    receiver->disconnect(ReasonCodes::Success);
    receiver.reset();

    // Reconnecting without a size limit must not deliver the dropped packets after all.
    receiver = std::make_unique<FlashMQTestClient>();
    receiver->start();
    receiver->connectClient(ProtocolVersion::Mqtt5, false, 600, [&](Connect &connect) {
        connect.clientid = "TheReceiver";
        connect.receiveMax = receive_max;
    });

    usleep(250000);

    auto ro = receiver->receivedObjects.lock();
    QVERIFY(ro->receivedPublishes.empty());
}

/**
 * Like testQueuedPublishBiggerThanMaxPacketSizeIsDropped(), but for publishes to an on-line client.
 */
void MainTests::testOnlinePublishBiggerThanMaxPacketSizeReleasesQuota()
{
    const std::string topic = "maxpacketsize/online";
    const std::string big_payload(400, 'B');
    const uint16_t receive_max = 3;

    std::unique_ptr<FlashMQTestClient> receiver = std::make_unique<FlashMQTestClient>();
    receiver->start();
    receiver->connectClient(ProtocolVersion::Mqtt5, true, 600, [&](Connect &connect) {
        connect.clientid = "TheReceiver";
        connect.receiveMax = receive_max;
        connect.maxPacketSize = 120;
    });
    receiver->subscribe(topic, 1);

    FlashMQTestClient sender;
    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt5);

    for (int i = 0; i < receive_max; i++)
        sender.publish(topic, big_payload, 1);
    for (int i = 0; i < receive_max; i++)
        sender.publish(topic, "small", 1);

    receiver->waitForMessageCount(receive_max);
    usleep(100000);

    {
        auto ro = receiver->receivedObjects.lock();
        MYCASTCOMPARE(ro->receivedPublishes.size(), receive_max);
        QVERIFY(std::all_of(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [](MqttPacket &pack) { return pack.getPayloadCopy() == "small";}));
    }

    receiver->disconnect(ReasonCodes::Success);
    receiver.reset();

    receiver = std::make_unique<FlashMQTestClient>();
    receiver->start();
    receiver->connectClient(ProtocolVersion::Mqtt5, false, 600, [&](Connect &connect) {
        connect.clientid = "TheReceiver";
    });

    usleep(250000);

    auto ro = receiver->receivedObjects.lock();
    QVERIFY(ro->receivedPublishes.empty());
}

void MainTests::testUserProperties()
{
    FlashMQTestClient sender;
    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt5);

    FlashMQTestClient receiver5;
    receiver5.start();
    receiver5.connectClient(ProtocolVersion::Mqtt5);
    receiver5.subscribe("#", 1);

    FlashMQTestClient receiver3;
    receiver3.start();
    receiver3.connectClient(ProtocolVersion::Mqtt311);
    receiver3.subscribe("#", 1);

    Publish pub("I'm/going/to/leave/a/message", "boo", 1);
    pub.addUserProperty("mykey", "myval");
    pub.addUserProperty("mykeyhaha", "myvalhaha");
    sender.publish(pub);

    receiver5.waitForMessageCount(1);
    receiver3.waitForMessageCount(1);

    {
        auto ro5 = receiver5.receivedObjects.lock();

        MqttPacket &pack5 = ro5->receivedPublishes.front();

        const std::vector<std::pair<std::string, std::string>> *properties5 = pack5.getUserProperties();

        QVERIFY(properties5);
        MYCASTCOMPARE(properties5->size(), 2);

        const std::pair<std::string, std::string> &firstPair = properties5->operator[](0);
        const std::pair<std::string, std::string> &secondPair = properties5->operator[](1);

        QCOMPARE(firstPair.first, "mykey");
        QCOMPARE(firstPair.second, "myval");

        QCOMPARE(secondPair.first, "mykeyhaha");
        QCOMPARE(secondPair.second, "myvalhaha");
    }

    {
        auto ro3 = receiver3.receivedObjects.lock();
        MqttPacket &pack3 = ro3->receivedPublishes.front();
        const std::vector<std::pair<std::string, std::string>> *properties3 = pack3.getUserProperties();
        QVERIFY(properties3 == nullptr);
    }
}

void MainTests::testMessageExpiry()
{
    std::unique_ptr<FlashMQTestClient> receiver;

    auto makeReceiver = [&](){
        receiver = std::make_unique<FlashMQTestClient>();
        receiver->start();
        receiver->connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &c) {
            c.clientid = "pietje";
        });
    };

    makeReceiver();
    receiver->subscribe("#", 2);

    FlashMQTestClient sender;
    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt5, true, 120);

    Publish publishMe("a/b/c/d/e", "smoke", 1);
    publishMe.setExpireAfter(1);
    sender.publish(publishMe);

    // First we test that a message with an expiry set is still immediately delivered to active clients.

    receiver->waitForMessageCount(1);

    {
        auto ro = receiver->receivedObjects.lock();
        QVERIFY(ro->receivedPublishes.size() == 1);
        QCOMPARE(ro->receivedPublishes.front().getTopic(), "a/b/c/d/e");
        QCOMPARE(ro->receivedPublishes.front().getPayloadCopy(), "smoke");
    }

    // Then we test delivering it to an offline client and see if we get it if we are fast enough.

    receiver.reset();
    publishMe.setExpireAfter(1);
    sender.publish(publishMe);
    usleep(300000);
    makeReceiver();
    receiver->waitForMessageCount(1);

    {
        auto ro = receiver->receivedObjects.lock();
        MYCASTCOMPARE(ro->receivedPublishes.size(), 1);
        QCOMPARE(ro->receivedPublishes.front().getTopic(), "a/b/c/d/e");
        QCOMPARE(ro->receivedPublishes.front().getPayloadCopy(), "smoke");
    }

    // Then we test delivering it to an offline client that comes back too late.

    publishMe.setExpireAfter(1);
    receiver.reset();
    sender.publish(publishMe);
    usleep(2100000);
    makeReceiver();
    usleep(100000);
    receiver->waitForMessageCount(0);
    auto ro = receiver->receivedObjects.lock();
    QVERIFY(ro->receivedPublishes.empty());

}

/**
 * @brief MainTests::testExpiredQueuedMessages Tests whether expiring messages clear out and make room in the send quota / receive maximum.
 */
void MainTests::testExpiredQueuedMessages()
{
    ConfFileTemp confFile;
    confFile.writeLine("allow_anonymous yes");
    confFile.writeLine("max_qos_msg_pending_per_client 32");
    confFile.closeFile();

    std::vector<std::string> args {"--config-file", confFile.getFilePath()};

    cleanup();
    init(args);

    std::vector<ProtocolVersion> versions { ProtocolVersion::Mqtt311, ProtocolVersion::Mqtt5 };

    for (ProtocolVersion version : versions)
    {
        FlashMQTestClient sender;
        sender.start();
        sender.connectClient(ProtocolVersion::Mqtt5, true, 120);

        std::unique_ptr<FlashMQTestClient> receiver;

        auto makeReceiver = [&]() {
            receiver = std::make_unique<FlashMQTestClient>();
            receiver->start();
            receiver->connectClient(version, false, 120, [](Connect &c) {
                c.clientid = "ReceiverDude01";
            });
        };

        makeReceiver();
        receiver->subscribe("#", 2);
        receiver.reset();

        Publish expiringPub("this/one/expires", "Calimex", 1);
        expiringPub.setExpireAfter(1);

        sender.publish(expiringPub);

        for (int i = 0; i < 35; i++)
        {
            Publish normalPub(formatString("topic/%d", i), "adsf", 1);
            sender.publish(normalPub);
        }

        makeReceiver();

        try
        {
            receiver->waitForMessageCount(32);
        }
        catch (std::exception &ex)
        {
            auto ro = receiver->receivedObjects.lock();
            MYCASTCOMPARE(ro->receivedPublishes.size(), 32);
        }

        {
            auto ro = receiver->receivedObjects.lock();

            MYCASTCOMPARE(ro->receivedPublishes.size(), 32);
            QVERIFY(std::any_of(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [](MqttPacket &p) {
                return p.getTopic() == "this/one/expires";
            }));
        }

        receiver.reset();

        for (int i = 0; i < 20; i++)
        {
            Publish normalPub(formatString("late/topic/%d", i), "adsf", 1);
            sender.publish(normalPub);
        }

        sender.publish(expiringPub);
        usleep(2000000);

        // Now that we've waited, there should be an extra spot.

        for (int i = 0; i < 15; i++)
        {
            Publish normalPub(formatString("topic/%d", i), "adsf", 1);
            sender.publish(normalPub);
        }

        makeReceiver();

        try
        {
            receiver->waitForMessageCount(32);
        }
        catch (std::exception &ex)
        {
            auto ro = receiver->receivedObjects.lock();
            MYCASTCOMPARE(ro->receivedPublishes.size(), 32);
        }

        auto ro = receiver->receivedObjects.lock();

        MYCASTCOMPARE(ro->receivedPublishes.size(), 32);
        QVERIFY(std::none_of(ro->receivedPublishes.begin(), ro->receivedPublishes.end(), [](MqttPacket &p) {
            return p.getTopic() == "this/one/expires";
        }));

        int pi = 0;

        for (int i = 0; i < 20; i++)
        {
            QCOMPARE(ro->receivedPublishes[pi++].getTopic(), formatString("late/topic/%d", i));
        }

        for (int i = 0; i < 12; i++)
        {
            QCOMPARE(ro->receivedPublishes[pi++].getTopic(), formatString("topic/%d", i));
        }

        MYCASTCOMPARE(pi, 32);
    }
}

/**
 * @brief MainTests::testQoSPublishQueue tests the queue and it's insertion order linked list.
 */
void MainTests::testQoSPublishQueue()
{
    QoSPublishQueue q;
    uint16_t id = 1;

    std::shared_ptr<QueuedPublish> qp;

    {
        Publish p1("one", "onepayload", 1);
        q.queuePublish(std::move(p1), id++, std::optional<std::string>());

        qp = q.popNext();
        QVERIFY(qp);
        QCOMPARE(qp->getPublish().topic, "one");
        QCOMPARE(qp->getPublish().payload, "onepayload");
        qp = q.popNext();
        QVERIFY(!qp);
    }

    {
        Publish p1("two", "asdf", 1);
        Publish p2("three", "wer", 1);
        q.queuePublish(std::move(p1), id++, std::optional<std::string>());
        q.queuePublish(std::move(p2), id++, std::optional<std::string>());

        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "two");
        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "three");
        qp = q.popNext();
        QVERIFY(!qp);
    }

    {
        Publish p1("four", "asdf", 1);
        Publish p2("five", "wer", 1);
        Publish p3("six", "wer", 1);
        q.queuePublish(std::move(p1), id++, std::optional<std::string>());
        q.queuePublish(std::move(p2), id++, std::optional<std::string>());
        q.queuePublish(std::move(p3), id++, std::optional<std::string>());

        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "four");
        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "five");
        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "six");
        qp = q.popNext();
        QVERIFY(!qp);
    }

    // Remove middle
    {
        uint16_t idToRemove = 0;

        Publish p1("seven", "asdf", 1);
        Publish p2("eight", "wer", 1);
        Publish p3("nine", "wer", 1);
        q.queuePublish(std::move(p1), id++, std::optional<std::string>());
        idToRemove = id;
        q.queuePublish(std::move(p2), id++, std::optional<std::string>());
        q.queuePublish(std::move(p3), id++, std::optional<std::string>());

        q.erase(idToRemove);

        Publish p4("tool2eW7", "wer", 1);
        q.queuePublish(std::move(p4), id++, std::optional<std::string>());

        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "seven");
        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "nine");
        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "tool2eW7");
        qp = q.popNext();
        QVERIFY(!qp);
    }

    // Remove first
    {
        uint16_t idToRemove = 0;

        Publish p1("ten", "asdf", 1);
        Publish p2("eleven", "wer", 1);
        Publish p3("twelve", "wer", 1);
        idToRemove = id;
        q.queuePublish(std::move(p1), id++, std::optional<std::string>());
        q.queuePublish(std::move(p2), id++, std::optional<std::string>());
        q.queuePublish(std::move(p3), id++, std::optional<std::string>());

        q.erase(idToRemove);

        Publish p4("iew2Bie1", "wer", 1);
        q.queuePublish(std::move(p4), id++, std::optional<std::string>());

        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "eleven");
        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "twelve");
        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "iew2Bie1");
        qp = q.popNext();
        QVERIFY(!qp);
    }

    // Remove last
    {
        uint16_t idToRemove = 0;

        Publish p1("13", "asdf", 1);
        Publish p2("14", "wer", 1);
        Publish p3("15", "wer", 1);
        q.queuePublish(std::move(p1), id++, std::optional<std::string>());
        q.queuePublish(std::move(p2), id++, std::optional<std::string>());
        idToRemove = id;
        q.queuePublish(std::move(p3), id++, std::optional<std::string>());

        q.erase(idToRemove);

        Publish p4("16", "wer", 1);
        q.queuePublish(std::move(p4), id++, std::optional<std::string>());

        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "13");
        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "14");
        qp = q.popNext();
        QCOMPARE(qp->getPublish().topic, "16");
        qp = q.popNext();
        QVERIFY(!qp);
    }
}

/**
 * relies on the leak sanitizer as part of ASAN.
 */
void MainTests::testQoSPublishQueueMemoryLeak()
{
    QoSPublishQueue q;

    uint16_t id = 1;

    Publish p1("one", "onepayload", 1);
    q.queuePublish(std::move(p1), id++, std::optional<std::string>());

    Publish p2("one", "onepayload", 1);
    q.queuePublish(std::move(p2), id++, std::optional<std::string>());

    FMQ_VERIFY(q.size() == 2);
}

void MainTests::testTimePointToAge()
{
    std::chrono::time_point<std::chrono::steady_clock> now = std::chrono::steady_clock::now();
    auto past = now - std::chrono::seconds(11);

    auto p = ageFromTimePoint(past);
    auto pastCalculated = timepointFromAge(p);

    std::chrono::seconds diff = std::chrono::duration_cast<std::chrono::seconds>(pastCalculated - past);
    MYCASTCOMPARE(diff.count(), 0);
}

void MainTests::testMosquittoPasswordFile()
{
    std::vector<ProtocolVersion> versions { ProtocolVersion::Mqtt311, ProtocolVersion::Mqtt5 };

    ConfFileTemp passwd_file;
    passwd_file.writeLine("one:$6$JCNyGIZwxpaB++iTCwiT2e80YX6mEFymRCkRpHkm50dNP8IfHMWz97BdadZVsZCCC9yr7/OXxAbdfAVk71xqyA==$AL25hdhMm0CkQ3/nxtgGJ96xfSv6hCAf7aHZby8mZWnkNxmvRnuu6fHWi6yvyr1EjPD4P9vmIvKwqvdKEVDLLQ==");
    passwd_file.writeLine("two:$7$101$QVgLoPCu8Lb9A6HRYFhcsIsYqE1QR5elwDr7oioyNw7n5OMqdpM0Xk+Iacbj+ZvXiIVihFYEVDgJMkr8vAR08A==$xTJ1tbPTZcaJH+ie9gXUDumHqdJYpGCMXW/asC/qMrdobawqU2tpBHzvJnm2VfsYCwgchOCegI8RvYt1IAUivg==");
    passwd_file.closeFile();

    ConfFileTemp confFile;
    confFile.writeLine(formatString("mosquitto_password_file %s", passwd_file.getFilePath().c_str()));
    confFile.writeLine("allow_anonymous false");
    confFile.closeFile();

    std::vector<std::string> args {"--config-file", confFile.getFilePath()};

    cleanup();
    init(args);

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
            connect.username = "one";
            connect.password = "one";
        });

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
            connect.username = "two";
            connect.password = "two";
        });

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
            connect.username = "two";
            connect.password = "wrongpasswordforexistinguser";
        });

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
            connect.username = "erqwerq";
            connect.password = "nonexistinguser";
        });

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
    }
}

void MainTests::testOverrideAllowAnonymousToTrue()
{
    ConfFileTemp passwd_file;
    passwd_file.writeLine("one:$6$JCNyGIZwxpaB++iTCwiT2e80YX6mEFymRCkRpHkm50dNP8IfHMWz97BdadZVsZCCC9yr"
                          "7/OXxAbdfAVk71xqyA==$AL25hdhMm0CkQ3/nxtgGJ96xfSv6hCAf7aHZby8mZWnkNxmvRnuu6f"
                          "HWi6yvyr1EjPD4P9vmIvKwqvdKEVDLLQ==");
    passwd_file.closeFile();

    ConfFileTemp confFile;
    confFile.writeLine(formatString("mosquitto_password_file %s", passwd_file.getFilePath().c_str()));
    confFile.writeLine("allow_anonymous false");
    confFile.writeLine(R"(
listen {
        protocol mqtt
        port 2883
        allow_anonymous true
}
listen {
        protocol mqtt
        port 2884
})");
    confFile.closeFile();

    std::vector<std::string> args {"--config-file", confFile.getFilePath()};

    cleanup();
    init(args);

    // With users, both listeners should act the same.
    for (int port : {2883, 2884})
    {
        {
            FlashMQTestClient client;
            client.start();
            client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                connect.username = "one";
                connect.password = "one";
            }, port);

            auto ro = client.receivedObjects.lock();
            auto ack = ro->receivedPackets.front();
            ConnAckData ackData = ack.parseConnAckData();
            QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
        }

        {
            FlashMQTestClient client;
            client.start();
            client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                    connect.username = "one";
                    connect.password = "wrong";
                }, port);

            auto ro = client.receivedObjects.lock();
            auto ack = ro->receivedPackets.front();
            ConnAckData ackData = ack.parseConnAckData();
            QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
        }
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, 2883);

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, 2884);

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                connect.username = "doesntexist";
                connect.password = "asdf";
            }, 2883); // allow_anonymous true override

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                connect.username = "doesntexist";
                connect.password = "asdf";
            }, 2884); // allow_anonymous false global setting.

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
    }

    // Test empty password for existing user. It should not think it's anonymous.
    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                connect.username = "one";
                connect.password = "";
            }, 2883); // allow_anonymous true global setting.

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
    }
}

void MainTests::testOverrideAllowAnonymousToFalse()
{
    ConfFileTemp passwd_file;
    passwd_file.writeLine("one:$6$JCNyGIZwxpaB++iTCwiT2e80YX6mEFymRCkRpHkm50dNP8IfHMWz97BdadZVsZCCC9yr"
                          "7/OXxAbdfAVk71xqyA==$AL25hdhMm0CkQ3/nxtgGJ96xfSv6hCAf7aHZby8mZWnkNxmvRnuu6f"
                          "HWi6yvyr1EjPD4P9vmIvKwqvdKEVDLLQ==");
    passwd_file.closeFile();

    ConfFileTemp confFile;
    confFile.writeLine(formatString("mosquitto_password_file %s", passwd_file.getFilePath().c_str()));
    confFile.writeLine("allow_anonymous true");
    confFile.writeLine("zero_byte_username_is_anonymous true");
    confFile.writeLine(R"(
listen {
        protocol mqtt
        port 2883
        allow_anonymous false
}
listen {
        protocol mqtt
        port 2884
})");
    confFile.closeFile();

    std::vector<std::string> args {"--config-file", confFile.getFilePath()};

    cleanup();
    init(args);

    // With users, both listeners should act the same.
    for (int port : {2883, 2884})
    {
        {
            FlashMQTestClient client;
            client.start();
            client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                    connect.username = "one";
                    connect.password = "one";
                }, port);

            auto ro = client.receivedObjects.lock();
            auto ack = ro->receivedPackets.front();
            ConnAckData ackData = ack.parseConnAckData();
            QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
        }

        {
            FlashMQTestClient client;
            client.start();
            client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                    connect.username = "one";
                    connect.password = "wrong";
                }, port);

            auto ro = client.receivedObjects.lock();
            auto ack = ro->receivedPackets.front();
            ConnAckData ackData = ack.parseConnAckData();
            QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
        }
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, 2883);

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, 2884);

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
    }

    // Test 'zero_byte_username_is_anonymous true'
    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt311, false, 120, [](Connect &connect) {
                connect.username = "";
                connect.password = "wrong";
            }, 2884);

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                connect.username = "doesntexist";
                connect.password = "asdf";
            }, 2883); // allow_anonymous false override

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                connect.username = "doesntexist";
                connect.password = "asdf";
            }, 2884); // allow_anonymous true global setting.

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
    }
}

void MainTests::testKeepAllowAnonymousFalse()
{
    ConfFileTemp passwd_file;
    passwd_file.writeLine("one:$6$JCNyGIZwxpaB++iTCwiT2e80YX6mEFymRCkRpHkm50dNP8IfHMWz97BdadZVsZCCC9yr"
                          "7/OXxAbdfAVk71xqyA==$AL25hdhMm0CkQ3/nxtgGJ96xfSv6hCAf7aHZby8mZWnkNxmvRnuu6f"
                          "HWi6yvyr1EjPD4P9vmIvKwqvdKEVDLLQ==");
    passwd_file.closeFile();

    ConfFileTemp confFile;
    confFile.writeLine(formatString("mosquitto_password_file %s", passwd_file.getFilePath().c_str()));
    confFile.writeLine("allow_anonymous false");
    confFile.writeLine(R"(
listen {
        protocol mqtt
        port 2883
        allow_anonymous false
}
listen {
        protocol mqtt
        port 2884
})");
    confFile.closeFile();

    std::vector<std::string> args {"--config-file", confFile.getFilePath()};

    cleanup();
    init(args);

    // With users, both listeners should act the same.
    for (int port : {2883, 2884})
    {
        {
            FlashMQTestClient client;
            client.start();
            client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                    connect.username = "one";
                    connect.password = "one";
                }, port);

            auto ro = client.receivedObjects.lock();
            auto ack = ro->receivedPackets.front();
            ConnAckData ackData = ack.parseConnAckData();
            QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
        }

        {
            FlashMQTestClient client;
            client.start();
            client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                    connect.username = "one";
                    connect.password = "wrong";
                }, port);

            auto ro = client.receivedObjects.lock();
            auto ack = ro->receivedPackets.front();
            ConnAckData ackData = ack.parseConnAckData();
            QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
        }
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, 2883);

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, 2884);

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
    }
}

void MainTests::testAllowAnonymousWithoutPasswordsLoaded()
{
    ConfFileTemp confFile;
    confFile.writeLine("allow_anonymous true");
    confFile.writeLine(R"(
listen {
        protocol mqtt
        port 2883
        allow_anonymous true
}
listen {
        protocol mqtt
        port 2884
}
listen {
        protocol mqtt
        port 2885
        allow_anonymous false
})");
    confFile.closeFile();

    std::vector<std::string> args {"--config-file", confFile.getFilePath()};

    cleanup();
    init(args);

    // With users, both listeners should act the same.
    for (int port : {2883, 2884})
    {
        {
            FlashMQTestClient client;
            client.start();
            client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                    connect.username = "one";
                    connect.password = "one";
                }, port);

            auto ro = client.receivedObjects.lock();
            auto ack = ro->receivedPackets.front();
            ConnAckData ackData = ack.parseConnAckData();
            QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
        }

        {
            FlashMQTestClient client;
            client.start();
            client.connectClient(ProtocolVersion::Mqtt5, false, 120, [](Connect &connect) {
                    connect.username = "one";
                    connect.password = "wrong";
                }, port);

            auto ro = client.receivedObjects.lock();
            auto ack = ro->receivedPackets.front();
            ConnAckData ackData = ack.parseConnAckData();
            QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
        }
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, 2883);

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, 2884);

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::Success);
    }

    {
        FlashMQTestClient client;
        client.start();
        client.connectClient(ProtocolVersion::Mqtt5, 2885); // allow_anonymous false

        auto ro = client.receivedObjects.lock();
        auto ack = ro->receivedPackets.front();
        ConnAckData ackData = ack.parseConnAckData();
        QCOMPARE(ackData.reasonCode, ReasonCodes::NotAuthorized);
    }
}


void MainTests::testAddrMatchesSubnetIpv4()
{
    struct sockaddr_in reference_addr;
    memset(&reference_addr, 0, sizeof(struct sockaddr_in));
    reference_addr.sin_family = AF_INET;
    QVERIFY(inet_pton(AF_INET, "12.13.14.15", &reference_addr.sin_addr) == 1);

    const std::list<std::string> positives = {"12.13.14.15", "12.13.14.15/24", "12.13.14.00/24", "0.0.0.0/0"};
    const std::list<std::string> negatives = {"12.13.99.00/24", "12.13.14.16/32", "11.13.14.15/32", "12.13.14.16"};

    for(const std::string &network : positives)
    {
        Network net(network);
        QVERIFY2(net.match(&reference_addr), formatString("'%s' failed", network.c_str()).c_str());
    }

    for(const std::string &network : negatives)
    {
        Network net(network);
        QVERIFY2(!net.match(&reference_addr), formatString("'%s' failed", network.c_str()).c_str());
    }

}

void MainTests::testAddrMatchesSubnetIpv6()
{
    struct sockaddr_in6 reference_addr;
    memset(&reference_addr, 0, sizeof(struct sockaddr_in6));
    reference_addr.sin6_family = AF_INET6;
    QVERIFY(inet_pton(AF_INET6, "2001:db8::1", &reference_addr.sin6_addr) == 1);

    const std::list<std::string> positives = {"2001:db8::1", "2001:db8:0::1", "2001:db8::1337:2/64", "2001:db8:2001:db8:1337::2/32", "3001:db8:2001:db8:1337::2/0"};
    const std::list<std::string> negatives = {"2002:db8::1", "2001:db8::2", "2003:db8::1/64"};

    for(const std::string &network : positives)
    {
        Network net(network);
        QVERIFY2(net.match(&reference_addr), formatString("Equality '%s' failed", network.c_str()).c_str());
    }

    for(const std::string &network : negatives)
    {
        Network net(network);
        QVERIFY2(!net.match(&reference_addr), formatString("Inequality '%s' failed", network.c_str()).c_str());
    }

    for (int i = 0; i < 128; i++)
    {
        std::string addressWithMask = formatString("2001:db8:0::1/%d", i);
        Network net(addressWithMask);
        QVERIFY2(net.match(&reference_addr), formatString("Fail mask range equal check: %s", addressWithMask.c_str()).c_str());
    }

    for (int i = 1; i < 128; i++)
    {
        std::string addressWithMask = formatString("f001:db8:0::1/%d", i);
        Network net(addressWithMask);
        Network netCopy(net);
        QVERIFY2(!netCopy.match(&reference_addr), formatString("Fail mask range not equal check: %s", addressWithMask.c_str()).c_str());
    }

}

void MainTests::testPublishToItself()
{
    FlashMQTestClient client;
    client.start();
    client.connectClient(ProtocolVersion::Mqtt5);

    client.subscribe("mytopic", 1, false);

    try
    {
        client.publish("mytopic", "mypayload", 1);
    }
    catch (std::exception &ex)
    {
        QVERIFY2(false, ex.what());
    }

    try
    {
        client.waitForMessageCount(1);
    }
    catch (std::exception &ex)
    {
        QVERIFY2(false, ex.what());
    }

    auto ro = client.receivedObjects.lock();
    MYCASTCOMPARE(ro->receivedPublishes.size(), 1);
}

void MainTests::testNoLocalPublishToItself()
{
    FlashMQTestClient client;
    client.start();
    client.connectClient(ProtocolVersion::Mqtt5);

    client.subscribe("mytopic", 1, true);

    try
    {
        client.publish("mytopic", "mypayload", 1);
    }
    catch (std::exception &ex)
    {
        QVERIFY2(false, ex.what());
    }

    usleep(1000000);

    auto ro = client.receivedObjects.lock();
    MYCASTCOMPARE(ro->receivedPublishes.size(), 0);
}

void MainTests::testTopicMatchingInSubscriptionTreeHelper(const std::string &subscribe_topic, const std::string &publish_topic, int match_count)
{
    if (!isValidSubscribePath(subscribe_topic))
        throw std::runtime_error("invalid test: subscribe topic invalid");

    if (!isValidPublishPath(publish_topic))
        throw std::runtime_error("Invalid test: invalid publish topic: " + publish_topic);

    SubscriptionStore store;

    const std::vector<std::string> subscribe_subtopics = splitTopic(subscribe_topic);
    const std::vector<std::string> publish_subtopics = splitTopic(publish_topic);

    std::shared_ptr<ThreadData> td;
    const Settings *settings = ThreadGlobals::getSettings();
    std::shared_ptr<Client> client = std::make_shared<Client>(ClientType::Normal, -1, td, FmqSsl(), ConnectionProtocol::Mqtt, HaProxyMode::Off, nullptr, *settings, false);
    client->setClientProperties(ProtocolVersion::Mqtt5, "mytestclient", {}, "myusername", true, 60);
    store.registerClientAndKickExistingOne(client);

    store.addSubscription(client->getSession(), 0, subscribe_subtopics, 0, false, false, "", 0);

    std::vector<ReceivingSubscriber> receivers;
    store.publishRecursively(publish_subtopics.begin(), publish_subtopics.end(), store.root.get(), receivers, "fakeclientid", {});

    QVERIFY2(std::distance(receivers.begin(), receivers.end()) == match_count, publish_topic.c_str());
}

void MainTests::testTopicMatchingInSubscriptionTree()
{
    testTopicMatchingInSubscriptionTreeHelper("match/this/topic/#", "match/this/topic/wer");
    testTopicMatchingInSubscriptionTreeHelper("match/this/topic/#", "match/this/topic/wer/zxcvzxcv");

    testTopicMatchingInSubscriptionTreeHelper("match/+/topic/#", "match/this/topic/wer/zxcvzxcv");
    testTopicMatchingInSubscriptionTreeHelper("match/+/topic/+", "match/wer/topic/bbb");

    testTopicMatchingInSubscriptionTreeHelper("match/+/topic/+", "match/wer/topic/bbb/eee", 0);
    testTopicMatchingInSubscriptionTreeHelper("match/+/topic/+/wer/#", "match/uwoeirv.m/topic/bbb/eee", 0);

    testTopicMatchingInSubscriptionTreeHelper("#", "match/wer/topic/bbb/eee");
    testTopicMatchingInSubscriptionTreeHelper("+/+/topic/+", "zcccvcv/wer/topic/haha");
    testTopicMatchingInSubscriptionTreeHelper("a/b/c/d/#", "a/b/c/d/e");
    testTopicMatchingInSubscriptionTreeHelper("a/#", "a");
    testTopicMatchingInSubscriptionTreeHelper("a/#", "a/b");
    testTopicMatchingInSubscriptionTreeHelper("/#", "/b");
    testTopicMatchingInSubscriptionTreeHelper("/#", "/b/wer");
    testTopicMatchingInSubscriptionTreeHelper("a/b/c/d/#", "a/b/c/d/e/f");
    testTopicMatchingInSubscriptionTreeHelper("a/b/c/d/#", "a/b/c/", 0);
    testTopicMatchingInSubscriptionTreeHelper("a/b/c/d/#", "a/b/c", 0);

    testTopicMatchingInSubscriptionTreeHelper("a/b/c/d/#", "a/b/c/d");

    // Taken from testTopicsMatch(), but that test will be removed.
    testTopicMatchingInSubscriptionTreeHelper("#", "asdf/b/sdf");
    testTopicMatchingInSubscriptionTreeHelper("#", "/one/two/asdf");
    testTopicMatchingInSubscriptionTreeHelper("#", "/one/two/asdf/");
    testTopicMatchingInSubscriptionTreeHelper("+/+/+/+/+", "/one/two/asdf/");
    testTopicMatchingInSubscriptionTreeHelper("+/+/#", "/one/two/asdf/");
    testTopicMatchingInSubscriptionTreeHelper("+/+/#", "/1234567890abcdef/two/asdf/");
    testTopicMatchingInSubscriptionTreeHelper("+/+/#", "/1234567890abcdefg/two/asdf/");
    testTopicMatchingInSubscriptionTreeHelper("+/+/#", "/1234567890abcde/two/asdf/");
    testTopicMatchingInSubscriptionTreeHelper("+/+/#", "1234567890abcde//two/asdf/");
    testTopicMatchingInSubscriptionTreeHelper("+/santa", "/one/two/asdf/", 0);
    testTopicMatchingInSubscriptionTreeHelper("+/+/+/+/", "/one/two/asdf/a", 0);
    testTopicMatchingInSubscriptionTreeHelper("+/one/+/+/", "/one/two/asdf/a", 0);
}

void MainTests::testStartsWith()
{
    FMQ_VERIFY(startsWith("", ""));
    FMQ_VERIFY(startsWith("a", ""));
    FMQ_VERIFY(startsWith("abcd", "abc"));
    FMQ_VERIFY(startsWith("a", ""));

    FMQ_VERIFY(!startsWith("abc", "abcd"));
    FMQ_VERIFY(!startsWith("abcd", "bcd"));
    FMQ_VERIFY(!startsWith("", "a"));
}

void MainTests::forkingTestForkingTestServer()
{
    cleanup();

    MainAppAsFork app;
    app.start();
    app.waitForStarted();

    FlashMQTestClient sender;
    FlashMQTestClient receiver;

    sender.start();
    receiver.start();

    receiver.connectClient(ProtocolVersion::Mqtt5);
    receiver.subscribe("#", 0);

    sender.connectClient(ProtocolVersion::Mqtt5);
    sender.publish("bla", "payload", 0);

    receiver.waitForMessageCount(1);
    auto ro = receiver.receivedObjects.lock();
    MYCASTCOMPARE(ro->receivedPublishes.size(), 1);
}

/**
 * There was a regression in 1.17.2 that caused publish packets to be sent before connacks. This tests for that.
 */
void MainTests::testPacketOrderOnSessionPickup()
{
    // First start with clean_start to reset the session.
    std::unique_ptr<FlashMQTestClient> receiver = std::make_unique<FlashMQTestClient>();
    receiver->start();
    receiver->connectClient(ProtocolVersion::Mqtt5, true, 600, [](Connect &connect) {
        connect.clientid = "TheReceiver";
    });
    receiver->subscribe("subscribe/path", 2);
    receiver->disconnect(ReasonCodes::Success);
    receiver.reset();

    const std::string payload = "We are testing";

    FlashMQTestClient sender;
    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt311);

    Publish p1("subscribe/path", payload, 2);
    sender.publish(p1);

    // Now we connect again, and we should now pick up the existing session.
    receiver = std::make_unique<FlashMQTestClient>();
    receiver->start();
    receiver->connectClient(ProtocolVersion::Mqtt5, false, 600, [](Connect &connect) {
        connect.clientid = "TheReceiver";
    });

    receiver->waitForPacketCount(3);
    auto ro = receiver->receivedObjects.lock();

    FMQ_COMPARE(ro->receivedPackets.at(0).packetType, PacketType::CONNACK);
    FMQ_COMPARE(ro->receivedPackets.at(1).packetType, PacketType::PUBLISH);
    FMQ_COMPARE(ro->receivedPackets.at(2).packetType, PacketType::PUBREL);
}

void MainTests::testSessionTakeoverOtherUsername()
{
    for (ProtocolVersion p : {ProtocolVersion::Mqtt311, ProtocolVersion::Mqtt5})
    {
        FlashMQTestClient client1;
        client1.start();
        client1.connectClient(p, true, 600, [](Connect &connect) {
            connect.clientid = "TheReceiver";
            connect.username = "mark";
        });

        {
            auto ro1 = client1.receivedObjects.lock();
            auto &pack = ro1->receivedPackets.at(0);
            FMQ_COMPARE(pack.packetType, PacketType::CONNACK);
            ConnAckData ackData = pack.parseConnAckData();
            FMQ_COMPARE(ackData.reasonCode, ReasonCodes::Success);
        }

        FlashMQTestClient client2;
        client2.start();
        client2.connectClient(p, true, 600, [](Connect &connect) {
            connect.clientid = "TheReceiver";
            connect.username = "marktwain";
        });

        {
            auto ro2 = client2.receivedObjects.lock();
            auto &pack = ro2->receivedPackets.at(0);
            FMQ_COMPARE(pack.packetType, PacketType::CONNACK);
            ConnAckData ackData = pack.parseConnAckData();
            int expectedCode = p == ProtocolVersion::Mqtt5 ? static_cast<int>(ReasonCodes::NotAuthorized) : static_cast<int>(ConnAckReturnCodes::NotAuthorized);
            FMQ_COMPARE(static_cast<int>(ackData.reasonCode), expectedCode);
        }
    }
}

void MainTests::testCorrelationData()
{
    FlashMQTestClient client1;
    client1.start();
    client1.connectClient(ProtocolVersion::Mqtt5);
    client1.subscribe("several/sub/topics", 1);

    {
        FlashMQTestClient sender;
        sender.start();
        sender.connectClient(ProtocolVersion::Mqtt5);

        Publish pub("several/sub/topics", "payload", 1);
        pub.correlationData = "INsI8czE8y3IZBxY";
        sender.publish(pub);
    }

    client1.waitForMessageCount(1);
    auto ro = client1.receivedObjects.lock();

    auto &pack = ro->receivedPublishes.at(0);
    FMQ_COMPARE(pack.publishData.correlationData, "INsI8czE8y3IZBxY");
    FMQ_COMPARE(pack.getTopic(), "several/sub/topics");
    FMQ_COMPARE(pack.getPayloadView(), "payload");
}

/**
 * QoS 2 messages that got PUBREC but no PUBCOMP still count towards the client's receive maximum after a
 * reconnect [MQTT-4.9.0-2]. Before, a reconnect reset the quota to full while those packet IDs stayed in use.
 */
void MainTests::testFlowControlQuotaAfterReconnectWithInflightQoS2()
{
    const std::string receiver_id = "flowcontrol_receiver";
    const std::string topic = "flowcontrol/topic";

    auto waitUntil = [](std::function<bool()> f) {
        for (int i = 0; i < 200 && !f(); i++)
            usleep(10000);
        return f();
    };

    auto pubRelCount = [](FlashMQTestClient &c) {
        auto ro = c.receivedObjects.lock();
        return std::count_if(ro->receivedPackets.begin(), ro->receivedPackets.end(), [](const MqttPacket &p) {
            return p.packetType == PacketType::PUBREL;
        });
    };

    auto connectReceiver = [&](FlashMQTestClient &c) {
        c.dontSendPubComp = true;
        c.start();
        c.connectClient(ProtocolVersion::Mqtt5, false, 120, [&](Connect &connect) {
            connect.clientid = receiver_id;
            connect.receiveMax = 3;
        });
    };

    FlashMQTestClient sender;
    sender.start();
    sender.connectClient(ProtocolVersion::Mqtt5);

    {
        FlashMQTestClient receiver;
        connectReceiver(receiver);
        receiver.subscribe(topic, 2);

        for (int i = 0; i < 3; i++)
            sender.publish(topic, "payload", 2);

        receiver.waitForMessageCount(3);
        QVERIFY(waitUntil([&]() { return pubRelCount(receiver) == 3; }));
    }

    FlashMQTestClient receiver2;
    connectReceiver(receiver2);

    // The server resends the PUBRELs for the three unfinished flows.
    QVERIFY(waitUntil([&]() { return pubRelCount(receiver2) == 3; }));

    std::shared_ptr<Session> session = globals->subscriptionStore.lockSession(receiver_id);
    QVERIFY(session);

    uint16_t inflight_id = 0;

    {
        MutexLocked<Session::QoSData> qos_locked = session->qos.lock();
        MYCASTCOMPARE(qos_locked->outgoingQoS2MessageIds.size(), 3);
        QVERIFY(qos_locked->flowControlExhausted());
        inflight_id = *qos_locked->outgoingQoS2MessageIds.begin();
    }

    // With the quota used up, a new QoS message must not be delivered.
    sender.publish(topic, "payload", 2);
    usleep(300000);
    MYCASTCOMPARE(receiver2.receivedObjects.lock()->receivedPublishes.size(), 0);

    // Completing one flow gives back exactly one.
    PubResponse pubComp(ProtocolVersion::Mqtt5, PacketType::PUBCOMP, ReasonCodes::Success, inflight_id);
    receiver2.getClient()->writeMqttPacketAndBlameThisClient(pubComp);

    QVERIFY(waitUntil([&]() {
        MutexLocked<Session::QoSData> qos_locked = session->qos.lock();
        return !qos_locked->flowControlExhausted();
    }));

    {
        MutexLocked<Session::QoSData> qos_locked = session->qos.lock();
        MYCASTCOMPARE(qos_locked->outgoingQoS2MessageIds.size(), 2);
        QVERIFY(!qos_locked->packetIdInUse(inflight_id));
    }
}

/**
 * A PUBREC for a packet ID the server never sent must not be recorded as an in-flight QoS 2 flow, for both
 * persistent sessions and sessions that are destroyed on disconnect. The server still answers with a PUBREL.
 */
void MainTests::testPubRecForUnknownIdNotRecorded()
{
    auto waitUntil = [](std::function<bool()> f) {
        for (int i = 0; i < 200 && !f(); i++)
            usleep(10000);
        return f();
    };

    auto pubRelIds = [](FlashMQTestClient &c) {
        std::vector<uint16_t> result;
        auto ro = c.receivedObjects.lock();
        for (MqttPacket &p : ro->receivedPackets)
        {
            if (p.packetType == PacketType::PUBREL)
                result.push_back(p.getPacketId());
        }
        return result;
    };

    for (const uint32_t session_expiry : {0u, 120u})
    {
        const std::string receiver_id = "pubrec_receiver_" + std::to_string(session_expiry);
        const std::string topic = "pubrec/topic";

        FlashMQTestClient sender;
        sender.start();
        sender.connectClient(ProtocolVersion::Mqtt5);

        FlashMQTestClient receiver;
        receiver.dontSendPubComp = true;
        receiver.start();
        receiver.connectClient(ProtocolVersion::Mqtt5, true, session_expiry, [&](Connect &connect) {
            connect.clientid = receiver_id;
        });
        receiver.subscribe(topic, 2);

        // A real QoS 2 flow, left unfinished.
        sender.publish(topic, "payload", 2);
        receiver.waitForMessageCount(1);
        QVERIFY(waitUntil([&]() { return pubRelIds(receiver).size() == 1; }));

        std::shared_ptr<Session> session = globals->subscriptionStore.lockSession(receiver_id);
        QVERIFY(session);

        uint16_t real_id = 0;
        {
            MutexLocked<Session::QoSData> qos_locked = session->qos.lock();
            MYCASTCOMPARE(qos_locked->outgoingQoS2MessageIds.size(), 1);
            real_id = *qos_locked->outgoingQoS2MessageIds.begin();
        }

        // A PUBREC for an ID the server never sent.
        const uint16_t made_up_id = real_id + 1000;
        PubResponse pubRec(ProtocolVersion::Mqtt5, PacketType::PUBREC, ReasonCodes::Success, made_up_id);
        receiver.getClient()->writeMqttPacketAndBlameThisClient(pubRec);

        // The server still answers with a PUBREL...
        QVERIFY(waitUntil([&]() { return pubRelIds(receiver).size() == 2; }));
        MYCASTCOMPARE(pubRelIds(receiver).back(), made_up_id);

        // ...but doesn't record it.
        {
            MutexLocked<Session::QoSData> qos_locked = session->qos.lock();
            MYCASTCOMPARE(qos_locked->outgoingQoS2MessageIds.size(), 1);
            QVERIFY(qos_locked->outgoingQoS2MessageIds.count(real_id) == 1);
            QVERIFY(qos_locked->outgoingQoS2MessageIds.count(made_up_id) == 0);
        }
    }
}

/**
 * The read buffer stopped growing when doubling it would exceed the max packet size. But, the usable space of a circular buffer
 * is one less than its capacity, so a packet of exactly max_packet_size (or any size above the last power of two) never fit. The
 * client then stopped being read from, with a full buffer that never drained.
 */
void MainTests::testMaxSizePacketFitsInReadBuffer()
{
    const std::vector<uint32_t> max_packet_sizes {4096, 6000};

    for (const uint32_t max_packet_size : max_packet_sizes)
    {
        ConfFileTemp confFile;
        confFile.writeLine("allow_anonymous yes");
        confFile.writeLine("client_initial_buffer_size 1024");
        confFile.writeLine("client_max_write_buffer_size 4096");
        confFile.writeLine("max_packet_size " + std::to_string(max_packet_size));
        confFile.closeFile();

        std::vector<std::string> args {"--config-file", confFile.getFilePath()};

        cleanup();
        init(args);

        FlashMQTestClient sender;
        sender.start();
        sender.connectClient(ProtocolVersion::Mqtt311);

        // Size the payload so the whole packet is exactly the max packet size. The remaining length encoding grows with it, so measure.
        Publish pub("a/b", std::string(max_packet_size, 'x'), 1);
        {
            MqttPacket sizeCheck(ProtocolVersion::Mqtt311, pub);
            sizeCheck.setPacketId(1);
            pub.payload.resize(pub.payload.size() - (sizeCheck.getSizeIncludingNonPresentHeader() - max_packet_size));
        }

        MqttPacket pubPack(ProtocolVersion::Mqtt311, pub);
        pubPack.setPacketId(1);
        MYCASTCOMPARE(pubPack.getSizeIncludingNonPresentHeader(), max_packet_size);

        // Throws when there is no PUBACK.
        sender.publish(pub);

        // And the connection still works after that.
        sender.publish("a/b", "small", 1);
    }
}
