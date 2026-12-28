#include "asock_buffer.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <cstring>
#include <deque>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
int main(int argc, char* argv[])
{
    ::testing::InitGoogleTest(&argc, argv);
    //::testing::GTEST_FLAG(filter) = "Basic.IncreaseData";
    //::testing::GTEST_FLAG(filter) = "Basic.LinearFreeSpaceBoundaryCase";
    //::testing::GTEST_FLAG(filter) = "Basic.Calculations";
    //::testing::GTEST_FLAG(filter) = "Basic.DirectWriteGet";
    //::testing::GTEST_FLAG(filter) = "Exceptional.BufferFull";
    //::testing::GTEST_FLAG(filter) = "AutoGrowingBuffer.AutoGrow4";
    // ::testing::GTEST_FLAG(filter) = "IncreaseBufferAndCopy.CopyData";
    return RUN_ALL_TESTS();
}

//-----------------------------------------------------------------------------
TEST(Basic, AppendAndGet) 
{
    char data[100];
    char dataOut[100];

    CumBuffer buffering; 
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Init()); //default buffer length
    EXPECT_EQ  (buffering.GetCurReadPos(), 0);
    EXPECT_EQ  (buffering.GetCurWritePos(), 0);
    ASSERT_TRUE(cumbuffer::OP_RSLT_NO_DATA == buffering.GetData(3, dataOut));

    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"aaa", 3);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(3, data));
    EXPECT_EQ  (buffering.GetCurWritePos(), 3);

    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"bbb", 3);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK ==buffering.Append(3, data));
    EXPECT_EQ  (buffering.GetCurWritePos(), 6);
    EXPECT_EQ  (buffering.GetCumulatedLen(), 6);

    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_INVALID_LEN == buffering.GetData(7, dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK == buffering.GetData(6, dataOut));
    EXPECT_STREQ("aaabbb", dataOut);
    EXPECT_EQ   (buffering.GetCurReadPos(), 6);
    EXPECT_EQ   (buffering.GetCurWritePos(), 6);


}

//-----------------------------------------------------------------------------
TEST(Basic, AppendAndGetLoop) 
{
    char data[100];
    char dataOut[100];

    CumBuffer buffering;
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Init(9)); 
    EXPECT_EQ( buffering.GetCurReadPos(), 0);
    EXPECT_EQ( buffering.GetCurWritePos(), 0);

    for(int i =0; i < 30; i++)
    {
        memset(data, 0x00, sizeof(data));
        memcpy(data, (void*)"aaa", 3);
        ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(3, data));

        memset(data, 0x00, sizeof(data));
        memcpy(data, (void*)"abbb", 4);
        ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(4, data));
        EXPECT_EQ  (buffering.GetCumulatedLen(), 7);

        memset(dataOut, 0x00, sizeof(dataOut));
        ASSERT_TRUE (cumbuffer::OP_RSLT_INVALID_LEN == buffering.GetData(8, dataOut));
        ASSERT_TRUE (cumbuffer::OP_RSLT_OK == buffering.GetData(4, dataOut));
        EXPECT_STREQ("aaaa", dataOut);

        memset(dataOut, 0x00, sizeof(dataOut));
        ASSERT_TRUE (cumbuffer::OP_RSLT_OK == buffering.GetData(3, dataOut));
        EXPECT_STREQ("bbb", dataOut);
    }
}

//-----------------------------------------------------------------------------
TEST(Basic, LinearTest1) 
{
    char data[100];
    char dataOut[100];

    CumBuffer buffering; 
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Init(10)); 
    EXPECT_EQ  (buffering.GetCapacity(),        10);
    EXPECT_EQ  (buffering.GetCurReadPos(),      0);
    EXPECT_EQ  (buffering.GetCurWritePos(),      0);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    0);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 10);

    // append 7
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"a.....b", 7);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(7, data));
    EXPECT_EQ  (buffering.GetCurReadPos(),      0);
    EXPECT_EQ  (buffering.GetCurWritePos(),      7);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    7);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 3);

    // get 4
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK == buffering.GetData(4, dataOut));
    EXPECT_STREQ("a...", dataOut);
    EXPECT_EQ  (buffering.GetCurReadPos(),      4);
    EXPECT_EQ  (buffering.GetCurWritePos(),      7);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    3);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(),  7);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 3);

    // append 5
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"c***d",5);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(5, data));
    EXPECT_EQ  (buffering.GetCurReadPos(),      4);
    EXPECT_EQ  (buffering.GetCurWritePos(),      2);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    8);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(),  2);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 2);

    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(8, dataOut));
    EXPECT_EQ(strncmp("..bc***d", dataOut, 8 ), 0 ); 
}

//-----------------------------------------------------------------------------
TEST(Basic, LinearTest2) 
{
    char data[100];
    char dataOut[100];

    CumBuffer buffering;
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Init(10)); 
    EXPECT_EQ   (buffering.GetTotalFreeSpace(), 10);
    EXPECT_EQ   (buffering.GetLinearFreeSpace(), 10);

    memcpy(data,(void*)"abcde", 5);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(5, data));
    EXPECT_EQ   (buffering.GetTotalFreeSpace(), 5);
    EXPECT_EQ   (buffering.GetLinearFreeSpace(), 5);

    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(5, dataOut));
    EXPECT_EQ(strncmp("abcde", dataOut, 5 ), 0 ); 
    EXPECT_EQ   (buffering.GetTotalFreeSpace(), 5);
    EXPECT_EQ   (buffering.GetLinearFreeSpace(), 5);

    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.ConsumeData(2));
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(3, dataOut));
    EXPECT_EQ(strncmp("cde", dataOut, 3 ), 0 ); 
    EXPECT_EQ   (buffering.GetTotalFreeSpace(), 7);
    EXPECT_EQ   (buffering.GetLinearFreeSpace(), 5);

    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.ConsumeData(2));
    EXPECT_EQ   (buffering.GetTotalFreeSpace(), 9);
    EXPECT_EQ   (buffering.GetLinearFreeSpace(), 5);
}

//-----------------------------------------------------------------------------
TEST(Basic, LinearTest3) 
{
    char data[100];
    char dataOut[100];

    CumBuffer buffering; 
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Init(10)); 
    EXPECT_EQ  (buffering.GetCapacity(),        10);
    EXPECT_EQ  (buffering.GetCurReadPos(),      0);
    EXPECT_EQ  (buffering.GetCurWritePos(),      0);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    0);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 10);

    // append 3
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"aaa", 3);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(3, data));
    EXPECT_EQ  (buffering.GetCurReadPos(),      0);
    EXPECT_EQ  (buffering.GetCurWritePos(),      3);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    3);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 7);

    // append 4
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"bbbb", 4);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(4, data));
    EXPECT_EQ  (buffering.GetCurReadPos(),      0);
    EXPECT_EQ  (buffering.GetCurWritePos(),      7);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    7);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 3);

    // append 3
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"ccc", 3);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(3, data));
    EXPECT_EQ  (buffering.GetCurReadPos(),      0);
    EXPECT_EQ  (buffering.GetCurWritePos(),      10);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    10);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 0);

    // get 5
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK == buffering.GetData(5, dataOut));
    EXPECT_STREQ("aaabb", dataOut);
    EXPECT_EQ  (buffering.GetCurReadPos(),      5);
    EXPECT_EQ  (buffering.GetCurWritePos(),      10);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    5);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 5);

    // get 2
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK == buffering.GetData(2, dataOut));
    EXPECT_STREQ("bb", dataOut);
    EXPECT_EQ  (buffering.GetCurReadPos(),      7);
    EXPECT_EQ  (buffering.GetCurWritePos(),      10);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    3);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 7);

    // get 3
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK == buffering.GetData(3, dataOut));
    EXPECT_STREQ("ccc", dataOut);
    EXPECT_EQ  (buffering.GetCurReadPos(),      10);
    EXPECT_EQ  (buffering.GetCurWritePos(),      10);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    0);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 10);
    
    // append 3
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"ddd", 3);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(3, data));
    EXPECT_EQ  (buffering.GetCurReadPos(),      10);
    EXPECT_EQ  (buffering.GetCurWritePos(),      3);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    3);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 7);

    // append 4
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"eeee", 4);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(4, data));
    EXPECT_EQ  (buffering.GetCurReadPos(),      10);
    EXPECT_EQ  (buffering.GetCurWritePos(),      7);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    7);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 3);
    
    // get 4
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK == buffering.GetData(4, dataOut));
    EXPECT_STREQ("ddde", dataOut);
    EXPECT_EQ  (buffering.GetCurReadPos(),      4);
    EXPECT_EQ  (buffering.GetCurWritePos(),      7);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    3);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 3); //!!!

    // get 3
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK == buffering.GetData(3, dataOut));
    EXPECT_STREQ("eee", dataOut);
    EXPECT_EQ  (buffering.GetCurReadPos(),      7);
    EXPECT_EQ  (buffering.GetCurWritePos(),      7);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    0);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 3); //!!!
    
    // append 3
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"fff", 3);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(3, data));
    EXPECT_EQ  (buffering.GetCurReadPos(),      7);
    EXPECT_EQ  (buffering.GetCurWritePos(),      10);
    EXPECT_EQ  (buffering.GetCumulatedLen(),    3);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(), 7);
}    

//-----------------------------------------------------------------------------
TEST(Basic, LinearTest4) 
{
    char data[100];
    char dataOut[100];

    CumBuffer buffering;
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Init(10)); 

    memcpy(data,(void*)"abcde", 5);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(5, data));
    memcpy(data,(void*)"ghijk", 5);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(5, data));
    
    //buffer full
    EXPECT_EQ   (buffering.GetCurReadPos(), 0);
    EXPECT_EQ   (buffering.GetCurWritePos(), 10);

    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.GetData(10, dataOut));
    EXPECT_STREQ("abcdeghijk", dataOut);

    EXPECT_EQ   (buffering.GetCurReadPos(), 10);
    EXPECT_EQ   (buffering.GetCurWritePos(), 10);

    ASSERT_TRUE(cumbuffer::OP_RSLT_NO_DATA==buffering.GetData(1, dataOut));

    EXPECT_EQ   (buffering.GetTotalFreeSpace(), 10);
    EXPECT_EQ   (buffering.GetLinearFreeSpace(),10); 
}

//-----------------------------------------------------------------------------
TEST(Basic, IncreaseData) 
{
    char dataOut[100];

    CumBuffer buffering;
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Init(10)); 
    EXPECT_EQ   (buffering.GetTotalFreeSpace(), 10);

    memcpy( buffering.GetLinearAppendPtr(),(void*)"abcde", 5);

    buffering.IncreaseData(5);
    EXPECT_EQ   (buffering.GetTotalFreeSpace(), 5);

    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(5, dataOut));
    EXPECT_EQ(strncmp("abcde", dataOut, 5 ), 0 ); 
}

//-----------------------------------------------------------------------------
TEST(Basic, ConsumeData) 
{
    char data[100];
    char dataOut[100];

    CumBuffer buffering;
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Init(10)); 
    memcpy(data,(void*)"abcde", 5);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(5, data));

    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(5, dataOut));
    EXPECT_EQ(strncmp("abcde", dataOut, 5 ), 0 ); 

    ASSERT_TRUE(cumbuffer::OP_RSLT_INVALID_LEN == buffering.ConsumeData(11));
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.ConsumeData(2));
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(3, dataOut));
    EXPECT_EQ(strncmp("cde", dataOut, 3 ), 0 ); 
    EXPECT_EQ   (buffering.GetCurReadPos(), 2);
    EXPECT_EQ   (buffering.GetCumulatedLen(), 3);
}


//-----------------------------------------------------------------------------
TEST(Exceptional, BufferFull) 
{
    char data[100];
    char dataOut[100];

    CumBuffer buffering;
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Init(10)); 

    ASSERT_TRUE(cumbuffer::OP_RSLT_INVALID_LEN == buffering.Append(11, data));
    ASSERT_TRUE(cumbuffer::OP_RSLT_INVALID_LEN == buffering.Append(20, data));

    memcpy(data,(void*)"aaaaa", 5);
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Append(5, data));

    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(5, dataOut));
    EXPECT_EQ(strncmp("aaaaa", dataOut, 5 ), 0 ); 

    ASSERT_TRUE(cumbuffer::OP_RSLT_INVALID_LEN == buffering.GetData(10, dataOut));

    //-------- 
    memset(data, 0x00, sizeof(data));
    memcpy(data, (void*)"bbbbb", 5);
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK == buffering.Append(5, data));
    
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(10, dataOut));
    EXPECT_EQ(strncmp("aaaaabbbbb", dataOut, 10 ), 0 ); 
    
    EXPECT_EQ   (buffering.GetCumulatedLen(), 10);
    EXPECT_EQ   (buffering.GetCurWritePos(), 10);
    ASSERT_TRUE (cumbuffer::OP_RSLT_INVALID_LEN ==buffering.GetData(11, dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_INVALID_LEN ==buffering.GetData(20, dataOut));

    //-------- append when full 
    memset(data, 0x00, sizeof(data));
    memcpy(data, (void*)"ccc", 3);
    ASSERT_TRUE(cumbuffer::OP_RSLT_BUFFER_FULL == buffering.Append(3, data));
    EXPECT_EQ   (buffering.GetCumulatedLen(), 10);

    //-------- 
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.GetData(3, dataOut));
    EXPECT_STREQ("aaa", dataOut);
    EXPECT_EQ   (buffering.GetCurReadPos(), 3);
    EXPECT_EQ   (buffering.GetCumulatedLen(), 7);
    ASSERT_TRUE (cumbuffer::OP_RSLT_BUFFER_FULL == buffering.Append(4, data));
    ASSERT_TRUE (cumbuffer::OP_RSLT_INVALID_LEN ==buffering.GetData(8, dataOut));

    //-------- 
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"ccc", 3);
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(3, data));

    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(10, dataOut));
    EXPECT_EQ(strncmp("aabbbbbccc", dataOut, 10 ), 0 ); 

    EXPECT_EQ   (buffering.GetCurWritePos(), 3);
    EXPECT_EQ   (buffering.GetCumulatedLen(), 10);
    ASSERT_TRUE (cumbuffer::OP_RSLT_INVALID_LEN ==buffering.GetData(11, dataOut));

    //-------- append when full 
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"ddd", 3);
    ASSERT_TRUE(cumbuffer::OP_RSLT_BUFFER_FULL == buffering.Append(3, data));
    EXPECT_EQ   (buffering.GetCumulatedLen(), 10);

    //-------- 
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.GetData(3, dataOut));
    EXPECT_STREQ("aab", dataOut);
    EXPECT_EQ   (buffering.GetCurReadPos(), 6);
    EXPECT_EQ   (buffering.GetCumulatedLen(), 7);
    ASSERT_TRUE (cumbuffer::OP_RSLT_INVALID_LEN ==buffering.GetData(8, dataOut));

    //-------- 
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"ddd", 3);
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(3, data));
    EXPECT_EQ   (buffering.GetCurWritePos(), 6);
    EXPECT_EQ   (buffering.GetCurReadPos(), 6);

    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(10, dataOut));
    EXPECT_EQ(strncmp("bbbbcccddd", dataOut, 10 ), 0 ); 

    EXPECT_EQ   (buffering.GetCumulatedLen(), 10);
    ASSERT_TRUE (cumbuffer::OP_RSLT_INVALID_LEN ==buffering.GetData(11, dataOut));

    //-------- append when full 
    memset(data, 0x00, sizeof(data));
    memcpy(data,(void*)"eeeeee", 6);
    ASSERT_TRUE(cumbuffer::OP_RSLT_BUFFER_FULL == buffering.Append(6, data));
    EXPECT_EQ   (buffering.GetCumulatedLen(), 10);

    //-------- 
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.GetData(6, dataOut));
    EXPECT_STREQ("bbbbcc", dataOut);
    EXPECT_EQ   (buffering.GetCurReadPos(), 2);
    EXPECT_EQ   (buffering.GetCurWritePos(), 6);
    EXPECT_EQ   (buffering.GetCumulatedLen(), 4);
    ASSERT_TRUE (cumbuffer::OP_RSLT_INVALID_LEN ==buffering.GetData(5, dataOut));

    //-------- 
    memset(data, 0x00, sizeof(data));
    memcpy(data,(void*)"eeeeee", 6);
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(6, data));

    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(10, dataOut));
    EXPECT_EQ(strncmp("cdddeeeeee", dataOut, 10 ), 0 ); 

    EXPECT_EQ   (buffering.GetCurReadPos(), 2);
    EXPECT_EQ   (buffering.GetCurWritePos(), 2);
    EXPECT_EQ   (buffering.GetCumulatedLen(), 10);
    ASSERT_TRUE (cumbuffer::OP_RSLT_INVALID_LEN ==buffering.GetData(11, dataOut));

    //-------- 
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.GetData(10, dataOut));
    EXPECT_STREQ("cdddeeeeee", dataOut);
    EXPECT_EQ   (buffering.GetCurReadPos(), 2);
    EXPECT_EQ   (buffering.GetCurWritePos(), 2);
    EXPECT_EQ   (buffering.GetCumulatedLen(), 0);
}
//-----------------------------------------------------------------------------
TEST(Exceptional, BufferFull2) 
{
    CumBuffer buffering;
    char data[100];
    char dataOut[100];
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Init(10)); 
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    0);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   0);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 10);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),10);
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"123456789", 9);
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(9, data));
    //---
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    9);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   9);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 1);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),1);
    //---
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.GetData(5, dataOut));
    EXPECT_STREQ("12345", dataOut);
    EXPECT_EQ  (buffering.GetCurReadPos(),     5);
    EXPECT_EQ  (buffering.GetCurWritePos(),    9);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   4);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 6);
    //--- write pos < read pos
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"abc", 3); 
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(3, data));
    EXPECT_EQ  (buffering.GetCurReadPos(),     5);
    EXPECT_EQ  (buffering.GetCurWritePos(),    2);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   7);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 3);
    // |0123456789|
    // ------------
    // |bc   6789a|
    // |  w       |
    // |     r    |
    //
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(7, dataOut));
    EXPECT_EQ(strncmp("6789abc", dataOut, 7 ), 0 ); 
    //--- make buffer full 
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"xxxxx", 5);
    ASSERT_TRUE(cumbuffer::OP_RSLT_BUFFER_FULL == buffering.Append(5, data));
    EXPECT_EQ   (buffering.GetCumulatedLen(), 7);
}

//-----------------------------------------------------------------------------
TEST(Basic, DirectWriteGet) 
{
    CumBuffer buffering;
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Init(10)); 
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),     0);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   0);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 10);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),10);

    //direct write to buffer
    memcpy( buffering.GetLinearAppendPtr(),(void*)"abcde", 5);
    buffering.IncreaseData(5); //after write, IncreaseData should be called

    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),     5);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   5);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 5);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),5);

    //direct access to read buffer (for no memcpy)
    EXPECT_EQ(strncmp("abcde", buffering.GetUnReadDataPtr(), 5 ), 0 ); 
    buffering.ConsumeData(5); //when buffer usage is finished, ConsumeData should be called

    EXPECT_EQ  (buffering.GetCurReadPos(),     5);
    EXPECT_EQ  (buffering.GetCurWritePos(),     5);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 10);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),5); //XXX linear available space !
    EXPECT_EQ  (buffering.GetCumulatedLen(),   0);
}

//-----------------------------------------------------------------------------
TEST(AutoGrowingBuffer, AutoGrow1) 
{
    CumBuffer buffering;
    char data[100];
    char dataOut[100];
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.InitAutoGrowing(10)); 
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    0);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   0);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 10);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),10);
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"abcdefghij", 10);
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(10, data));
    //---
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    10);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   10);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 0);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),0);
    // |0123456789|
    // ------------
    // |abcdefghij|
    // |          w|
    // |r         |
    //--- auto grow
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"xxxxx", 5);
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(5, data));
    // |01234567890123456789|
    // ----------------------
    // |abcdefghijxxxxx     |
    // |               w    |
    // |r                   |
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    15);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   15);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 5);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),5);
    //---
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(15, dataOut));
    EXPECT_EQ(strncmp("abcdefghijxxxxx", dataOut, 15 ), 0 ); 
}

//-----------------------------------------------------------------------------
TEST(AutoGrowingBuffer, AutoGrow2) 
{
    CumBuffer buffering;
    char data[100];
    char dataOut[100];
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.InitAutoGrowing(10)); 
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    0);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   0);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 10);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),10);
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"abcdefghi", 9);
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(9, data));
    //---
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    9);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   9);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 1);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),1);
    //---
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.GetData(5, dataOut));
    EXPECT_STREQ("abcde", dataOut);
    EXPECT_EQ  (buffering.GetCurReadPos(),     5);
    EXPECT_EQ  (buffering.GetCurWritePos(),    9);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   4);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 6);
    //--- make buffer full. write pos < read pos
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"!!!!!!", 6); 
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(6, data));
    EXPECT_EQ  (buffering.GetCurReadPos(),     5);
    EXPECT_EQ  (buffering.GetCurWritePos(),    5);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   10);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 0);
    // |0123456789|
    // ------------
    // |!!!!!fghi!|
    // |     w    |
    // |     r    |
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(10, dataOut));
    EXPECT_EQ(strncmp("fghi!!!!!!", dataOut, 10 ), 0 ); 
    //--- auto grow
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"?????", 5);
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(5, data));
    // |01234567890123456789|
    // ----------------------
    // |fghi!!!!!!?????     |
    // |               w    |
    // |r                   |
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    15);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   15);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 5);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),5);
    //---
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(15, dataOut));
    EXPECT_EQ(strncmp("fghi!!!!!!?????", dataOut, 15 ), 0 ); 
}

//-----------------------------------------------------------------------------
TEST(AutoGrowingBuffer, AutoGrow3) 
{
    CumBuffer buffering;
    char data[100];
    char dataOut[100];
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.InitAutoGrowing(10)); 
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    0);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   0);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 10);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),10);
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"123456789", 9);
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(9, data));
    //---
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    9);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   9);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 1);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),1);
    //---
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.GetData(5, dataOut));
    EXPECT_STREQ("12345", dataOut);
    EXPECT_EQ  (buffering.GetCurReadPos(),     5);
    EXPECT_EQ  (buffering.GetCurWritePos(),    9);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   4);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 6);
    //--- write pos < read pos
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"abc", 3); 
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(3, data));
    EXPECT_EQ  (buffering.GetCurReadPos(),     5);
    EXPECT_EQ  (buffering.GetCurWritePos(),    2);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   7);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 3);
    // |0123456789|
    // ------------
    // |bc   6789a|
    // |  w       |
    // |     r    |
    //
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(7, dataOut));
    EXPECT_EQ(strncmp("6789abc", dataOut, 7 ), 0 ); 
    //--- auto grow
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"xxxxx", 5);
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(5, data));
    // |01234567890123456789|
    // ----------------------
    // |6789abcxxxxx        |
    // |            w       |
    // |r                   |
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    12);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   12);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 8);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),8);
    //---
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(12, dataOut));
    EXPECT_EQ(strncmp("6789abcxxxxx", dataOut, 12 ), 0 ); 
}

//-----------------------------------------------------------------------------
TEST(AutoGrowingBuffer, AutoGrow4) 
{
    CumBuffer buffering;
    char data[100];
    char dataOut[100];
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.InitAutoGrowing(10)); 
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    0);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   0);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 10);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),10);
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"abcdef", 6);
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(6, data));
    // |0123456789|
    // ------------
    // |abcdef    |
    // |      w   |
    // |r         |
    //---
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),    6);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   6);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 4);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),4);
    //---
    memset(dataOut, 0x00, sizeof(dataOut));
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.GetData(2, dataOut));
    EXPECT_STREQ("ab", dataOut);
    // |0123456789|
    // ------------
    // |abcdef    |
    // |      w   |
    // |  r       |
    EXPECT_EQ  (buffering.GetCurReadPos(),     2);
    EXPECT_EQ  (buffering.GetCurWritePos(),    6);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   4);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 6);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),4);
    //--- auto grow
    memset(data,0x00, sizeof(data));
    memcpy(data,(void*)"1234567", 7); 
    ASSERT_TRUE (cumbuffer::OP_RSLT_OK ==buffering.Append(7, data));
    // |01234567890123456789|
    // ----------------------
    // |abcdef1234567       |
    // |             w      |
    // |  r                 |
    EXPECT_EQ  (buffering.GetCurReadPos(),     2);
    EXPECT_EQ  (buffering.GetCurWritePos(),    13);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   11);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 9);
    //
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.PeekData(11, dataOut));
    EXPECT_EQ(strncmp("cdef1234567", dataOut, 11 ), 0 ); 
}


//-----------------------------------------------------------------------------
TEST(IncreaseBufferAndCopy, CopyData) {
    CumBuffer buffering;
    ASSERT_TRUE(cumbuffer::OP_RSLT_OK == buffering.Init(10)); 
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),     0);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   0);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 10);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),10);

    //direct write to buffer
    memcpy( buffering.GetLinearAppendPtr(),(void*)"abcde", 5);
    buffering.IncreaseData(5); 

    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),     5);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   5);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 5);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),5);

    buffering.IncreaseBufferAndCopyExisting(20); 
    EXPECT_EQ  (buffering.GetCapacity(), 20);
    EXPECT_EQ  (buffering.GetCurReadPos(),     0);
    EXPECT_EQ  (buffering.GetCurWritePos(),     5);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   5);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 15);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),15);
    
    memcpy( buffering.GetLinearAppendPtr(),(void*)"1234512345xxxxx", 15);
    buffering.IncreaseData(15);

    EXPECT_EQ(strncmp("abcde1234512345xxxxx", buffering.GetUnReadDataPtr(), 20 ), 0 ); 
    buffering.ConsumeData(20); 

    EXPECT_EQ  (buffering.GetCurReadPos(),     20);
    EXPECT_EQ  (buffering.GetCurWritePos(),     20);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 20);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),20);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   0);

    buffering.IncreaseBufferAndCopyExisting(40); 
    EXPECT_EQ  (buffering.GetCapacity(), 40);
    EXPECT_EQ  (buffering.GetCurReadPos(),     20);
    EXPECT_EQ  (buffering.GetCurWritePos(),     20);
    EXPECT_EQ  (buffering.GetTotalFreeSpace(), 40);
    EXPECT_EQ  (buffering.GetLinearFreeSpace(),20);
    EXPECT_EQ  (buffering.GetCumulatedLen(),   0);
}



// -----------------------------------------------------------------------------
// Additional edge-case and invariant tests.
// These tests intentionally cover binary data (including '\0'), exact boundary
// transitions, invalid arguments, repeated initialization, and model-based
// randomized operation sequences.

std::vector<char> MakeBytes(size_t len, unsigned seed = 0) {
    // push_back instead of bytes[i]: gcc 13 -O3 reports a false-positive
    // -Wstringop-overflow for the indexed form, which breaks the -Werror build.
    std::vector<char> bytes;
    bytes.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        // Include zero and high-bit bytes; do not rely on C-string semantics.
        bytes.push_back(static_cast<char>((i * 37u + seed * 19u) & 0xffu));
    }
    return bytes;
}

void ExpectBufferEquals(CumBuffer& buffer, const std::deque<char>& expected) {
    EXPECT_EQ(buffer.GetCumulatedLen(), expected.size());
    if (expected.empty()) return;

    std::vector<char> actual(expected.size());
    ASSERT_EQ(buffer.PeekData(actual.size(), actual.data()), cumbuffer::OP_RSLT_OK);
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(static_cast<unsigned char>(actual[i]),
                  static_cast<unsigned char>(expected[i])) << "byte index=" << i;
    }
}


TEST(EdgeCases, InitRejectsZeroAndCanRecover) {
    CumBuffer buffer;
    EXPECT_EQ(buffer.Init(0), cumbuffer::OP_RSLT_INVALID_LEN);
    EXPECT_EQ(buffer.GetCapacity(), 0u);
    EXPECT_EQ(buffer.Init(1), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.GetCapacity(), 1u);
    EXPECT_EQ(buffer.GetCumulatedLen(), 0u);
}

TEST(EdgeCases, ReinitializeDiscardsOldDataAndResetsCursors) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(8), cumbuffer::OP_RSLT_OK);
    char first[] = {'a', 'b', 'c'};
    ASSERT_EQ(buffer.Append(sizeof(first), first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(2), cumbuffer::OP_RSLT_OK);

    ASSERT_EQ(buffer.Init(5), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.GetCapacity(), 5u);
    EXPECT_EQ(buffer.GetCumulatedLen(), 0u);
    EXPECT_EQ(buffer.GetCurReadPos(), 0u);
    EXPECT_EQ(buffer.GetCurWritePos(), 0u);
    EXPECT_EQ(buffer.GetTotalFreeSpace(), 5u);
    EXPECT_EQ(buffer.GetLinearFreeSpace(), 5u);
    EXPECT_EQ(buffer.GetData(1, first), cumbuffer::OP_RSLT_NO_DATA);
}

TEST(EdgeCases, ResetEmptyAndNonEmptyBufferRepeatedly) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(7), cumbuffer::OP_RSLT_OK);
    buffer.ReSet();
    EXPECT_EQ(buffer.GetCurReadPos(), 0u);
    EXPECT_EQ(buffer.GetCurWritePos(), 0u);
    EXPECT_EQ(buffer.GetCumulatedLen(), 0u);

    char input[] = {'x', '\0', 'y', 'z'};
    ASSERT_EQ(buffer.Append(sizeof(input), input), cumbuffer::OP_RSLT_OK);
    buffer.ReSet();
    EXPECT_EQ(buffer.GetCurReadPos(), 0u);
    EXPECT_EQ(buffer.GetCurWritePos(), 0u);
    EXPECT_EQ(buffer.GetCumulatedLen(), 0u);
    EXPECT_EQ(buffer.GetData(1, input), cumbuffer::OP_RSLT_NO_DATA);
}

TEST(EdgeCases, CapacityOneExactFillDrainAndRefill) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(1), cumbuffer::OP_RSLT_OK);
    char a = 'a';
    char b = 'b';
    char out = 0;
    EXPECT_EQ(buffer.Append(1, &a), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.Append(1, &b), cumbuffer::OP_RSLT_BUFFER_FULL);
    EXPECT_EQ(buffer.GetData(1, &out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(out, 'a');
    EXPECT_EQ(buffer.Append(1, &b), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.GetData(1, &out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(out, 'b');
}

TEST(EdgeCases, ExactCapacityAndOneByteOverCapacity) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(8), cumbuffer::OP_RSLT_OK);
    auto exact = MakeBytes(8, 3);
    auto too_large = MakeBytes(9, 4);
    EXPECT_EQ(buffer.Append(exact.size(), exact.data()), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.GetCumulatedLen(), 8u);
    EXPECT_EQ(buffer.Append(too_large.size(), too_large.data()), cumbuffer::OP_RSLT_INVALID_LEN);
    EXPECT_EQ(buffer.GetCumulatedLen(), 8u);
    std::vector<char> out(8);
    ASSERT_EQ(buffer.GetData(out.size(), out.data()), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(out, exact);
}

TEST(EdgeCases, ZeroLengthOperationsDoNotChangeState) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(4), cumbuffer::OP_RSLT_OK);
    char byte = 'q';
    EXPECT_EQ(buffer.Append(0, nullptr), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.PeekData(0, &byte), cumbuffer::OP_RSLT_NO_DATA);
    EXPECT_EQ(buffer.ConsumeData(0), cumbuffer::OP_RSLT_NO_DATA);
    EXPECT_EQ(buffer.GetData(0, &byte), cumbuffer::OP_RSLT_NO_DATA);
    EXPECT_EQ(buffer.GetCumulatedLen(), 0u);

    ASSERT_EQ(buffer.Append(1, &byte), cumbuffer::OP_RSLT_OK);
    const auto read_before = buffer.GetCurReadPos();
    const auto write_before = buffer.GetCurWritePos();
    EXPECT_EQ(buffer.Append(0, nullptr), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.PeekData(0, &byte), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.ConsumeData(0), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.GetData(0, &byte), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.GetCurReadPos(), read_before);
    EXPECT_EQ(buffer.GetCurWritePos(), write_before);
    EXPECT_EQ(buffer.GetCumulatedLen(), 1u);
}

TEST(EdgeCases, NullPointersAreRejectedWithoutChangingData) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(4), cumbuffer::OP_RSLT_OK);
    char input[] = {'a', 'b'};
    ASSERT_EQ(buffer.Append(2, input), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.Append(1, nullptr), cumbuffer::OP_RSLT_INVALID_USAGE);
    EXPECT_EQ(buffer.PeekData(1, nullptr), cumbuffer::OP_RSLT_INVALID_USAGE);
    EXPECT_EQ(buffer.GetData(1, nullptr), cumbuffer::OP_RSLT_INVALID_USAGE);
    EXPECT_EQ(buffer.GetCumulatedLen(), 2u);
    char out[2] = {};
    ASSERT_EQ(buffer.PeekData(2, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(out[0], 'a');
    EXPECT_EQ(out[1], 'b');
}

TEST(EdgeCases, FailedReadAndPeekLeaveCursorsAndContentsUnchanged) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(6), cumbuffer::OP_RSLT_OK);
    char input[] = {'a', 'b', 'c'};
    ASSERT_EQ(buffer.Append(3, input), cumbuffer::OP_RSLT_OK);
    const auto r = buffer.GetCurReadPos();
    const auto w = buffer.GetCurWritePos();
    char out[4] = {};
    EXPECT_EQ(buffer.PeekData(4, out), cumbuffer::OP_RSLT_INVALID_LEN);
    EXPECT_EQ(buffer.GetData(4, out), cumbuffer::OP_RSLT_INVALID_LEN);
    EXPECT_EQ(buffer.ConsumeData(4), cumbuffer::OP_RSLT_INVALID_LEN);
    EXPECT_EQ(buffer.GetCurReadPos(), r);
    EXPECT_EQ(buffer.GetCurWritePos(), w);
    EXPECT_EQ(buffer.GetCumulatedLen(), 3u);
    ASSERT_EQ(buffer.GetData(3, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, out + 3), "abc");
}

TEST(EdgeCases, BinaryPayloadRoundTripsIncludingNullAndHighBitBytes) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(32), cumbuffer::OP_RSLT_OK);
    const auto input = MakeBytes(32, 11);
    ASSERT_EQ(buffer.Append(input.size(), const_cast<char*>(input.data())), cumbuffer::OP_RSLT_OK);
    std::vector<char> peeked(input.size());
    ASSERT_EQ(buffer.PeekData(peeked.size(), peeked.data()), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(peeked, input);
    std::vector<char> output(input.size());
    ASSERT_EQ(buffer.GetData(output.size(), output.data()), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(output, input);
    EXPECT_EQ(buffer.GetCumulatedLen(), 0u);
}

TEST(EdgeCases, WrapAtEveryPossibleSingleByteBoundary) {
    for (size_t capacity = 2; capacity <= 17; ++capacity) {
        for (size_t prefix = 1; prefix < capacity; ++prefix) {
            CumBuffer buffer;
            ASSERT_EQ(buffer.Init(capacity), cumbuffer::OP_RSLT_OK);
            auto first = MakeBytes(prefix, static_cast<unsigned>(capacity + prefix));
            ASSERT_EQ(buffer.Append(first.size(), first.data()), cumbuffer::OP_RSLT_OK);
            ASSERT_EQ(buffer.ConsumeData(prefix), cumbuffer::OP_RSLT_OK);

            const size_t tail = capacity - prefix;
            const size_t wrap_len = std::min(prefix, capacity - tail);
            if (wrap_len == 0) continue;
            auto second = MakeBytes(wrap_len, static_cast<unsigned>(prefix));
            ASSERT_EQ(buffer.Append(second.size(), second.data()), cumbuffer::OP_RSLT_OK);
            std::deque<char> expected(second.begin(), second.end());
            ExpectBufferEquals(buffer, expected);
        }
    }
}

TEST(EdgeCases, PeekDoesNotConsumeAndRepeatedPeekIsStable) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(5), cumbuffer::OP_RSLT_OK);
    char input[] = {'1', '2', '3', '4'};
    ASSERT_EQ(buffer.Append(4, input), cumbuffer::OP_RSLT_OK);
    char first[4] = {};
    char second[4] = {};
    ASSERT_EQ(buffer.PeekData(4, first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.PeekData(4, second), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(first, 4), "1234");
    EXPECT_EQ(std::string(second, 4), "1234");
    EXPECT_EQ(buffer.GetCurReadPos(), 0u);
    EXPECT_EQ(buffer.GetCumulatedLen(), 4u);
}

TEST(EdgeCases, ConsumeInSeveralChunksAcrossWrap) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(7), cumbuffer::OP_RSLT_OK);
    char first[] = {'a', 'b', 'c', 'd', 'e'};
    ASSERT_EQ(buffer.Append(5, first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(4), cumbuffer::OP_RSLT_OK);
    char second[] = {'f', 'g', 'h', 'i', 'j'};
    ASSERT_EQ(buffer.Append(5, second), cumbuffer::OP_RSLT_OK);
    char out[6] = {};
    ASSERT_EQ(buffer.PeekData(6, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 6), "efghij");
    ASSERT_EQ(buffer.ConsumeData(1), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.GetData(5, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 5), "fghij");
    EXPECT_EQ(buffer.GetCumulatedLen(), 0u);
}

TEST(EdgeCases, AppendAfterReadCursorReachesCapacity) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(5), cumbuffer::OP_RSLT_OK);
    char input[] = {'a', 'b', 'c', 'd', 'e'};
    ASSERT_EQ(buffer.Append(5, input), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(5), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.GetCurReadPos(), 5u);
    EXPECT_EQ(buffer.GetCurWritePos(), 5u);
    char next[] = {'x', 'y'};
    ASSERT_EQ(buffer.Append(2, next), cumbuffer::OP_RSLT_OK);
    char out[2] = {};
    ASSERT_EQ(buffer.GetData(2, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 2), "xy");
}

TEST(EdgeCases, DirectWritePointerAndIncreaseDataAtExactEnd) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(4), cumbuffer::OP_RSLT_OK);
    char* ptr = buffer.GetLinearAppendPtr();
    ASSERT_NE(ptr, nullptr);
    std::memcpy(ptr, "abcd", 4);
    buffer.IncreaseData(4);
    EXPECT_EQ(buffer.GetCumulatedLen(), 4u);
    EXPECT_EQ(buffer.GetCurWritePos(), 4u);
    EXPECT_EQ(buffer.GetLinearFreeSpace(), 0u);
    char out[4] = {};
    ASSERT_EQ(buffer.GetData(4, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 4), "abcd");
}

TEST(EdgeCases, DirectWriteWrapAfterConsume) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(6), cumbuffer::OP_RSLT_OK);
    char first[] = {'a', 'b', 'c', 'd'};
    ASSERT_EQ(buffer.Append(4, first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(3), cumbuffer::OP_RSLT_OK);
    char* ptr = buffer.GetLinearAppendPtr();
    ASSERT_NE(ptr, nullptr);
    ASSERT_GE(buffer.GetLinearFreeSpace(), 2u);
    std::memcpy(ptr, "XY", 2);
    buffer.IncreaseData(2);
    char out[3] = {};
    ASSERT_EQ(buffer.GetData(3, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 3), "dXY");
}

TEST(EdgeCases, IncreaseBufferRejectsSmallerAndZeroCapacity) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(8), cumbuffer::OP_RSLT_OK);
    char input[] = {'a', 'b', 'c'};
    ASSERT_EQ(buffer.Append(3, input), cumbuffer::OP_RSLT_OK);
    EXPECT_FALSE(buffer.IncreaseBufferAndCopyExisting(7));
    EXPECT_FALSE(buffer.IncreaseBufferAndCopyExisting(0));
    EXPECT_EQ(buffer.GetCapacity(), 8u);
    char out[3] = {};
    ASSERT_EQ(buffer.GetData(3, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 3), "abc");
}

TEST(EdgeCases, AutoGrowFromEmptyAndRepeatedGrowth) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.InitAutoGrowing(2), cumbuffer::OP_RSLT_OK);
    std::string expected;
    for (size_t i = 0; i < 1000; ++i) {
        char chunk[2] = {static_cast<char>('a' + (i % 26)),
                         static_cast<char>('A' + (i % 26))};
        ASSERT_EQ(buffer.Append(2, chunk), cumbuffer::OP_RSLT_OK);
        expected.append(chunk, 2);
    }
    EXPECT_GE(buffer.GetCapacity(), expected.size());
    std::vector<char> output(expected.size());
    ASSERT_EQ(buffer.GetData(output.size(), output.data()), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(output.begin(), output.end()), expected);
}

TEST(EdgeCases, AutoGrowAfterWrappedReadWritePositions) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.InitAutoGrowing(8), cumbuffer::OP_RSLT_OK);
    char first[] = {'0', '1', '2', '3', '4', '5'};
    ASSERT_EQ(buffer.Append(6, first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(4), cumbuffer::OP_RSLT_OK);
    char second[] = {'6', '7', '8', '9', 'A'};
    ASSERT_EQ(buffer.Append(5, second), cumbuffer::OP_RSLT_OK);
    char third[] = {'B', 'C', 'D', 'E', 'F', 'G'};
    ASSERT_EQ(buffer.Append(6, third), cumbuffer::OP_RSLT_OK);
    char out[13] = {};
    ASSERT_EQ(buffer.PeekData(13, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 13), "456789ABCDEFG");
}

TEST(EdgeCases, AutoGrowDoesNotChangeFixedBufferModeAfterReinit) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.InitAutoGrowing(4), cumbuffer::OP_RSLT_OK);
    char first[] = {'a', 'b', 'c', 'd'};
    ASSERT_EQ(buffer.Append(4, first), cumbuffer::OP_RSLT_OK);
    char extra = 'e';
    ASSERT_EQ(buffer.Append(1, &extra), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.Init(4), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.Append(4, first), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.Append(1, &extra), cumbuffer::OP_RSLT_BUFFER_FULL);
}

TEST(EdgeCases, AppendInputMayAliasUnreadBufferRegion) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(8), cumbuffer::OP_RSLT_OK);
    char input[] = {'a', 'b', 'c', 'd'};
    ASSERT_EQ(buffer.Append(4, input), cumbuffer::OP_RSLT_OK);
    char* unread = buffer.GetUnReadDataPtr();
    ASSERT_NE(unread, nullptr);
    // Self-append from the current unread region must not corrupt source bytes.
    EXPECT_EQ(buffer.Append(2, unread), cumbuffer::OP_RSLT_OK);
    char out[6] = {};
    ASSERT_EQ(buffer.PeekData(6, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 6), "abcdab");
}

TEST(EdgeCases, ExhaustiveAppendConsumeAgainstDequeForSmallCapacities) {
    for (size_t capacity = 1; capacity <= 12; ++capacity) {
        for (size_t initial = 0; initial <= capacity; ++initial) {
            for (size_t consume = 0; consume <= initial; ++consume) {
                CumBuffer buffer;
                ASSERT_EQ(buffer.Init(capacity), cumbuffer::OP_RSLT_OK);
                std::deque<char> expected;
                auto first = MakeBytes(initial, static_cast<unsigned>(capacity + initial));
                if (initial) {
                    ASSERT_EQ(buffer.Append(initial, first.data()), cumbuffer::OP_RSLT_OK);
                    expected.insert(expected.end(), first.begin(), first.end());
                }
                if (consume) {
                    ASSERT_EQ(buffer.ConsumeData(consume), cumbuffer::OP_RSLT_OK);
                    for (size_t i = 0; i < consume; ++i) expected.pop_front();
                }
                const size_t remaining_space = capacity - expected.size();
                const size_t append_len = std::min(remaining_space, capacity - consume);
                auto second = MakeBytes(append_len, static_cast<unsigned>(consume + 9));
                if (append_len) {
                    EXPECT_EQ(buffer.Append(append_len, second.data()), cumbuffer::OP_RSLT_OK);
                    expected.insert(expected.end(), second.begin(), second.end());
                }
                ExpectBufferEquals(buffer, expected);
                std::vector<char> out(expected.size());
                if (!expected.empty()) {
                    ASSERT_EQ(buffer.GetData(out.size(), out.data()), cumbuffer::OP_RSLT_OK);
                    EXPECT_EQ(out.size(), expected.size());
                    for (size_t i = 0; i < out.size(); ++i)
                        EXPECT_EQ(static_cast<unsigned char>(out[i]),
                                  static_cast<unsigned char>(expected[i]));
                }
                EXPECT_EQ(buffer.GetCumulatedLen(), 0u);
            }
        }
    }
}

TEST(EdgeCases, DeterministicRandomOperationsMatchReferenceQueue) {
    constexpr unsigned kSeed = 0x5eed1234u;
    std::mt19937 rng(kSeed);
    for (size_t capacity = 1; capacity <= 32; ++capacity) {
        CumBuffer buffer;
        ASSERT_EQ(buffer.Init(capacity), cumbuffer::OP_RSLT_OK);
        std::deque<char> expected;

        for (size_t step = 0; step < 3000; ++step) {
            const unsigned operation = rng() % 4;
            if (operation <= 1) {
                const size_t len = 1 + (rng() % capacity);
                auto input = MakeBytes(len, static_cast<unsigned>(rng()));
                const bool fits = expected.size() + len <= capacity;
                const auto result = buffer.Append(len, input.data());
                EXPECT_EQ(result, fits ? cumbuffer::OP_RSLT_OK : cumbuffer::OP_RSLT_BUFFER_FULL)
                    << "seed=" << kSeed << " capacity=" << capacity << " step=" << step;
                if (fits) expected.insert(expected.end(), input.begin(), input.end());
            } else if (operation == 2) {
                const size_t len = expected.empty() ? 0 : (rng() % (expected.size() + 1));
                if (expected.empty()) {
                    EXPECT_EQ(buffer.ConsumeData(len), cumbuffer::OP_RSLT_NO_DATA);
                } else {
                    EXPECT_EQ(buffer.ConsumeData(len), cumbuffer::OP_RSLT_OK);
                    for (size_t i = 0; i < len; ++i) expected.pop_front();
                }
            } else {
                const size_t len = expected.empty() ? 1 : (rng() % (expected.size() + 1));
                std::vector<char> output(len ? len : 1, static_cast<char>(0x55));
                if (expected.empty()) {
                    EXPECT_EQ(buffer.PeekData(len, output.data()), cumbuffer::OP_RSLT_NO_DATA);
                } else {
                    ASSERT_EQ(buffer.PeekData(len, output.data()), cumbuffer::OP_RSLT_OK)
                        << "seed=" << kSeed << " capacity=" << capacity << " step=" << step;
                    for (size_t i = 0; i < len; ++i)
                        EXPECT_EQ(static_cast<unsigned char>(output[i]),
                                  static_cast<unsigned char>(expected[i]));
                }
            }
            EXPECT_EQ(buffer.GetCumulatedLen(), expected.size());
            EXPECT_EQ(buffer.GetTotalFreeSpace(), capacity - expected.size());
            ExpectBufferEquals(buffer, expected);
        }
    }
}

TEST(EdgeCases, LargePayloadAndManyWrapCycles) {
    constexpr size_t kCapacity = 257;
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(kCapacity), cumbuffer::OP_RSLT_OK);
    std::deque<char> expected;
    for (size_t round = 0; round < 500; ++round) {
        const size_t pre_consume = std::min(expected.size(), (round * 31) % 83);
        if (pre_consume) {
            ASSERT_EQ(buffer.ConsumeData(pre_consume), cumbuffer::OP_RSLT_OK);
            for (size_t i = 0; i < pre_consume; ++i) expected.pop_front();
        }

        const size_t len = 1 + (round * 73) % 127;
        auto input = MakeBytes(len, static_cast<unsigned>(round));
        ASSERT_LE(expected.size() + len, kCapacity);
        ASSERT_EQ(buffer.Append(len, input.data()), cumbuffer::OP_RSLT_OK);
        expected.insert(expected.end(), input.begin(), input.end());

        const size_t consume = std::min(expected.size(), (round * 29) % 91);
        if (consume) {
            ASSERT_EQ(buffer.ConsumeData(consume), cumbuffer::OP_RSLT_OK);
            for (size_t i = 0; i < consume; ++i) expected.pop_front();
        }
        ExpectBufferEquals(buffer, expected);
    }
}

TEST(EdgeCases, IncreaseBufferLinearizesWrappedUnreadData) {
    // Contract: growing the allocation must preserve the logical unread byte
    // sequence, even when that sequence currently spans the old ring boundary.
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(8), cumbuffer::OP_RSLT_OK);
    char first[] = {'a', 'b', 'c', 'd', 'e', 'f'};
    ASSERT_EQ(buffer.Append(6, first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(5), cumbuffer::OP_RSLT_OK);
    char second[] = {'g', 'h', 'i', 'j', 'k'};
    ASSERT_EQ(buffer.Append(5, second), cumbuffer::OP_RSLT_OK);

    ASSERT_EQ(buffer.IncreaseBufferAndCopyExisting(16), true);
    char out[6] = {};
    ASSERT_EQ(buffer.PeekData(6, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 6), "fghijk");
    EXPECT_EQ(buffer.GetCumulatedLen(), 6u);
}

TEST(EdgeCases, AppendAliasedSourceWhenDestinationWraps) {
    // The first wrapped write must not overwrite bytes that the second write
    // still needs to read from the caller's aliased source range.
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(8), cumbuffer::OP_RSLT_OK);
    char initial[] = {'a', 'b', 'c', 'd', 'e', 'f'};
    ASSERT_EQ(buffer.Append(6, initial), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(4), cumbuffer::OP_RSLT_OK);

    char* free_tail = buffer.GetLinearAppendPtr();
    ASSERT_NE(free_tail, nullptr);
    std::memcpy(free_tail, "gh", 2); // prepare adjacent bytes without committing them

    char* aliased_source = buffer.GetUnReadDataPtr(); // contiguous bytes are "efgh"
    ASSERT_NE(aliased_source, nullptr);
    ASSERT_EQ(buffer.Append(4, aliased_source), cumbuffer::OP_RSLT_OK);

    char out[6] = {};
    ASSERT_EQ(buffer.PeekData(6, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 6), "efefgh");
}

TEST(EdgeCases, UnreadDataPointerStartsAtLogicalReadCursor) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(8), cumbuffer::OP_RSLT_OK);
    char input[] = {'a', 'b', 'c', 'd', 'e', 'f'};
    ASSERT_EQ(buffer.Append(6, input), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(4), cumbuffer::OP_RSLT_OK);
    const char* unread = buffer.GetUnReadDataPtr();
    ASSERT_NE(unread, nullptr);
    EXPECT_EQ(*unread, 'e');
    EXPECT_EQ(buffer.GetLinearFreeSpace(), 2u);
}

TEST(EdgeCases, GrowToSameCapacityPreservesAllState) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(8), cumbuffer::OP_RSLT_OK);
    char input[] = {'a', 'b', 'c', 'd'};
    ASSERT_EQ(buffer.Append(4, input), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(2), cumbuffer::OP_RSLT_OK);
    const auto read_before = buffer.GetCurReadPos();
    const auto write_before = buffer.GetCurWritePos();
    ASSERT_EQ(buffer.IncreaseBufferAndCopyExisting(8), true);
    EXPECT_EQ(buffer.GetCurReadPos(), read_before);
    EXPECT_EQ(buffer.GetCurWritePos(), write_before);
    EXPECT_EQ(buffer.GetCumulatedLen(), 2u);
    char out[2] = {};
    ASSERT_EQ(buffer.PeekData(2, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 2), "cd");
}

//-----------------------------------------------------------------------------
// GetUnReadDataPtr() must not return one-past-the-end of the storage when
// cur_read_ == capacity and the unread data starts at index 0.
TEST(Regression, UnReadDataPtrWhenAllConsumedAtEndThenAppend) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(10), cumbuffer::OP_RSLT_OK);
    const char* const storage_begin = buffer.GetUnReadDataPtr(); // read pos is 0
    char first[] = "abcdefghij";
    ASSERT_EQ(buffer.Append(10, first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(10), cumbuffer::OP_RSLT_OK);
    char second[] = "xyz";
    ASSERT_EQ(buffer.Append(3, second), cumbuffer::OP_RSLT_OK);
    // |0123456789|
    // ------------
    // |xyz       |
    // |   w      |
    // |          r|
    const char* unread = buffer.GetUnReadDataPtr();
    ASSERT_EQ(unread - storage_begin, 0) << "pointer is outside of the storage";
    EXPECT_EQ(std::string(unread, 3), "xyz");
}

TEST(Regression, UnReadDataPtrWhenConsumeStopsExactlyAtEndOfWrappedData) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(10), cumbuffer::OP_RSLT_OK);
    const char* const storage_begin = buffer.GetUnReadDataPtr();
    char first[] = "abcdefgh";
    ASSERT_EQ(buffer.Append(8, first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(6), cumbuffer::OP_RSLT_OK);
    char second[] = "12345";
    ASSERT_EQ(buffer.Append(5, second), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(4), cumbuffer::OP_RSLT_OK); // "gh12"
    const char* unread = buffer.GetUnReadDataPtr();
    ASSERT_EQ(unread - storage_begin, 0) << "pointer is outside of the storage";
    EXPECT_EQ(std::string(unread, 3), "345");
}

//-----------------------------------------------------------------------------
// A full buffer whose cursors meet in the middle has no linear free space.
TEST(Regression, LinearFreeSpaceIsZeroWhenFullInTheMiddle) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(10), cumbuffer::OP_RSLT_OK);
    char first[] = "abcdefghij";
    ASSERT_EQ(buffer.Append(10, first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(5), cumbuffer::OP_RSLT_OK);
    char second[] = "12345";
    ASSERT_EQ(buffer.Append(5, second), cumbuffer::OP_RSLT_OK);
    // |0123456789|
    // ------------
    // |12345fghij|
    // |     w    |
    // |     r    |
    ASSERT_EQ(buffer.GetTotalFreeSpace(), 0u);
    EXPECT_EQ(buffer.GetLinearFreeSpace(), 0u);
}

TEST(Regression, DirectWriteGuidedByLinearFreeSpaceKeepsUnreadData) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(10), cumbuffer::OP_RSLT_OK);
    char first[] = "abcdefghij";
    ASSERT_EQ(buffer.Append(10, first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(5), cumbuffer::OP_RSLT_OK);
    char second[] = "12345";
    ASSERT_EQ(buffer.Append(5, second), cumbuffer::OP_RSLT_OK);

    // Typical recv() pattern: write as much as GetLinearFreeSpace() allows.
    const size_t writable = static_cast<size_t>(buffer.GetLinearFreeSpace());
    std::memset(buffer.GetLinearAppendPtr(), '#', writable);

    char out[10] = {};
    ASSERT_EQ(buffer.PeekData(10, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 10), "fghij12345") << "unread data was overwritten";
}

//-----------------------------------------------------------------------------
// GetLinearAppendPtr() moves cur_write_ from the end to 0. Growing the buffer
// right after that must not leave cur_write_ behind cur_read_.
TEST(Regression, IncreaseBufferAfterLinearAppendPtrKeepsUnreadData) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(10), cumbuffer::OP_RSLT_OK);
    char first[] = "abcdefghij";
    ASSERT_EQ(buffer.Append(10, first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(4), cumbuffer::OP_RSLT_OK);
    ASSERT_NE(buffer.GetLinearAppendPtr(), nullptr); // cur_write_ : 10 -> 0
    ASSERT_TRUE(buffer.IncreaseBufferAndCopyExisting(20));

    char second[] = "XY";
    ASSERT_EQ(buffer.Append(2, second), cumbuffer::OP_RSLT_OK);
    char out[8] = {};
    ASSERT_EQ(buffer.PeekData(8, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 8), "efghijXY");
}

TEST(Regression, IncreaseEmptyBufferAfterLinearAppendPtrThenAppend) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(10), cumbuffer::OP_RSLT_OK);
    char first[] = "abcdefghij";
    ASSERT_EQ(buffer.Append(10, first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(10), cumbuffer::OP_RSLT_OK);
    ASSERT_NE(buffer.GetLinearAppendPtr(), nullptr); // cur_write_ : 10 -> 0
    ASSERT_TRUE(buffer.IncreaseBufferAndCopyExisting(20));

    char second[] = "12345";
    ASSERT_EQ(buffer.Append(5, second), cumbuffer::OP_RSLT_OK);
    char out[5] = {};
    ASSERT_EQ(buffer.PeekData(5, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 5), "12345");
}

TEST(Regression, IncreaseEmptyBufferAfterLinearAppendPtrUsesWholeCapacity) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(10), cumbuffer::OP_RSLT_OK);
    char first[] = "abcdefghij";
    ASSERT_EQ(buffer.Append(10, first), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(10), cumbuffer::OP_RSLT_OK);
    ASSERT_NE(buffer.GetLinearAppendPtr(), nullptr);
    ASSERT_TRUE(buffer.IncreaseBufferAndCopyExisting(20));
    ASSERT_EQ(buffer.GetTotalFreeSpace(), 20u);

    auto second = MakeBytes(15, 1);
    ASSERT_EQ(buffer.Append(second.size(), second.data()), cumbuffer::OP_RSLT_OK);
    ExpectBufferEquals(buffer, std::deque<char>(second.begin(), second.end()));
}

//-----------------------------------------------------------------------------
// A moved-from buffer must not claim that it still holds data: its storage is
// gone, so PeekData()/GetData() would read through an invalid pointer.
TEST(Regression, MoveConstructorLeavesSourceEmpty) {
    CumBuffer source;
    ASSERT_EQ(source.Init(8), cumbuffer::OP_RSLT_OK);
    char input[] = "abcd";
    ASSERT_EQ(source.Append(4, input), cumbuffer::OP_RSLT_OK);

    CumBuffer target(std::move(source));
    char out[4] = {};
    ASSERT_EQ(target.GetData(4, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 4), "abcd");

    ASSERT_EQ(source.GetCumulatedLen(), 0u);
    EXPECT_EQ(source.GetCapacity(), 0u);
    EXPECT_EQ(source.PeekData(1, out), cumbuffer::OP_RSLT_NO_DATA);
    // and it can be initialized again
    ASSERT_EQ(source.Init(4), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(source.Append(4, input), cumbuffer::OP_RSLT_OK);
}

TEST(Regression, MoveAssignmentLeavesSourceEmpty) {
    CumBuffer source;
    ASSERT_EQ(source.Init(8), cumbuffer::OP_RSLT_OK);
    char input[] = "abcd";
    ASSERT_EQ(source.Append(4, input), cumbuffer::OP_RSLT_OK);

    CumBuffer target;
    ASSERT_EQ(target.Init(3), cumbuffer::OP_RSLT_OK);
    target = std::move(source);
    char out[4] = {};
    ASSERT_EQ(target.GetData(4, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 4), "abcd");

    ASSERT_EQ(source.GetCumulatedLen(), 0u);
    EXPECT_EQ(source.GetCapacity(), 0u);
    EXPECT_EQ(source.PeekData(1, out), cumbuffer::OP_RSLT_NO_DATA);
}

//-----------------------------------------------------------------------------
// std::vector throws std::length_error (not std::bad_alloc) above max_size().
// It must be reported as an error code, not escape as an exception.
TEST(Regression, HugeInitReturnsAllocFailedInsteadOfThrowing) {
    const size_t huge = std::numeric_limits<size_t>::max();
    CumBuffer buffer;
    EXPECT_NO_THROW(EXPECT_EQ(buffer.Init(huge), cumbuffer::OP_RSLT_ALLOC_FAILED));
    EXPECT_NO_THROW(EXPECT_EQ(buffer.InitAutoGrowing(huge), cumbuffer::OP_RSLT_ALLOC_FAILED));
}

TEST(Regression, HugeIncreaseReturnsFalseInsteadOfThrowing) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.Init(8), cumbuffer::OP_RSLT_OK);
    char input[] = "abcd";
    ASSERT_EQ(buffer.Append(4, input), cumbuffer::OP_RSLT_OK);
    EXPECT_NO_THROW(EXPECT_FALSE(
        buffer.IncreaseBufferAndCopyExisting(std::numeric_limits<size_t>::max())));
    EXPECT_EQ(buffer.GetCapacity(), 8u);
    char out[4] = {};
    ASSERT_EQ(buffer.PeekData(4, out), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(std::string(out, 4), "abcd");
}

//-----------------------------------------------------------------------------
// An auto growing buffer must accept data larger than its current capacity,
// doubling as many times as needed.
TEST(Regression, AutoGrowAppendLargerThanCapacityIntoEmptyBuffer) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.InitAutoGrowing(10), cumbuffer::OP_RSLT_OK);
    auto input = MakeBytes(11, 1);
    ASSERT_EQ(buffer.Append(input.size(), input.data()), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.GetCapacity(), 20u);
    ExpectBufferEquals(buffer, std::deque<char>(input.begin(), input.end()));
}

TEST(Regression, AutoGrowAppendDoublesUntilDataFits) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.InitAutoGrowing(10), cumbuffer::OP_RSLT_OK);
    char first[] = "abc";
    ASSERT_EQ(buffer.Append(3, first), cumbuffer::OP_RSLT_OK);
    auto second = MakeBytes(100, 2);
    ASSERT_EQ(buffer.Append(second.size(), second.data()), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.GetCapacity(), 160u); // 10 -> 20 -> 40 -> 80 -> 160
    std::deque<char> expected(first, first + 3);
    expected.insert(expected.end(), second.begin(), second.end());
    ExpectBufferEquals(buffer, expected);
}

TEST(Regression, AutoGrowAppendLargerThanCapacityAtEveryCursorPosition) {
    constexpr size_t kCapacity = 8;
    for (size_t shift = 0; shift <= kCapacity; ++shift) {
        for (size_t unread = 0; unread <= kCapacity; ++unread) {
            for (size_t len = kCapacity + 1; len <= kCapacity * 5; ++len) {
                CumBuffer buffer;
                ASSERT_EQ(buffer.InitAutoGrowing(kCapacity), cumbuffer::OP_RSLT_OK);
                auto skipped = MakeBytes(shift, 3);
                auto first = MakeBytes(unread, 4);
                auto second = MakeBytes(len, 5);
                if (shift) {
                    ASSERT_EQ(buffer.Append(shift, skipped.data()), cumbuffer::OP_RSLT_OK);
                    ASSERT_EQ(buffer.ConsumeData(shift), cumbuffer::OP_RSLT_OK);
                }
                ASSERT_EQ(buffer.Append(unread, first.data()), cumbuffer::OP_RSLT_OK);
                ASSERT_EQ(buffer.Append(len, second.data()), cumbuffer::OP_RSLT_OK)
                    << "shift=" << shift << " unread=" << unread << " len=" << len;
                std::deque<char> expected(first.begin(), first.end());
                expected.insert(expected.end(), second.begin(), second.end());
                ExpectBufferEquals(buffer, expected);
            }
        }
    }
}

TEST(Regression, AutoGrowAppendWithOverflowingLengthLeavesBufferUnchanged) {
    CumBuffer buffer;
    ASSERT_EQ(buffer.InitAutoGrowing(8), cumbuffer::OP_RSLT_OK);
    char input[] = "abcd";
    ASSERT_EQ(buffer.Append(4, input), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.Append(std::numeric_limits<size_t>::max(), input),
              cumbuffer::OP_RSLT_INVALID_LEN);
    EXPECT_EQ(buffer.GetCapacity(), 8u);
    ExpectBufferEquals(buffer, std::deque<char>(input, input + 4));
}

//-----------------------------------------------------------------------------
TEST(ContiguousData, NullIfNotContiguousOrTooShort) {
    CumBuffer buffer;
    EXPECT_EQ(buffer.GetContiguousData(1), nullptr); // not initialized
    ASSERT_EQ(buffer.Init(10), cumbuffer::OP_RSLT_OK);
    EXPECT_EQ(buffer.GetContiguousData(1), nullptr); // no data
    char first[] = "abcdefgh";
    ASSERT_EQ(buffer.Append(8, first), cumbuffer::OP_RSLT_OK);
    const char* const storage_begin = buffer.GetContiguousData(8);
    ASSERT_NE(storage_begin, nullptr);
    EXPECT_EQ(std::string(storage_begin, 8), "abcdefgh");
    EXPECT_EQ(buffer.GetContiguousData(9), nullptr); // only 8 bytes are stored
    ASSERT_EQ(buffer.ConsumeData(6), cumbuffer::OP_RSLT_OK);
    char second[] = "12345";
    ASSERT_EQ(buffer.Append(5, second), cumbuffer::OP_RSLT_OK);
    // |0123456789|
    // ------------
    // |345   gh12|
    ASSERT_NE(buffer.GetContiguousData(4), nullptr);
    EXPECT_EQ(std::string(buffer.GetContiguousData(4), 4), "gh12");
    EXPECT_EQ(buffer.GetContiguousData(5), nullptr); // wraps around
    ASSERT_EQ(buffer.ConsumeData(4), cumbuffer::OP_RSLT_OK);
    // the read position is at the end : the data starts at the front
    ASSERT_EQ(buffer.GetContiguousData(3), storage_begin);
    EXPECT_EQ(std::string(storage_begin, 3), "345");
}

//-----------------------------------------------------------------------------
// The rest of the packet is received into the free space behind its first part.
TEST(MoveToFront, PacketAtTheEndIsNotDivided) {
    CumBuffer buffer;
    buffer.MoveToFront(1); // not initialized : does nothing
    ASSERT_EQ(buffer.Init(10), cumbuffer::OP_RSLT_OK);
    buffer.MoveToFront(1); // no data : does nothing
    char received[] = "1234567abc";
    ASSERT_EQ(buffer.Append(10, received), cumbuffer::OP_RSLT_OK);
    ASSERT_EQ(buffer.ConsumeData(7), cumbuffer::OP_RSLT_OK);
    // |0123456789|
    // ------------
    // |       abc|
    buffer.MoveToFront(7);
    // |abc       |
    EXPECT_EQ(buffer.GetCurReadPos(), 0u);
    ASSERT_EQ(buffer.GetLinearFreeSpace(), 7u);
    memcpy(buffer.GetLinearAppendPtr(), "defg123", 7);
    buffer.IncreaseData(7);
    ASSERT_NE(buffer.GetContiguousData(7), nullptr);
    EXPECT_EQ(std::string(buffer.GetContiguousData(7), 7), "abcdefg");
}

TEST(MoveToFront, EveryPositionAndLength) {
    const size_t capacity = 9;
    for (size_t read = 0; read <= capacity; read++) {
        for (size_t len = 0; len <= capacity; len++) {
            for (size_t packet_len = len; packet_len <= capacity; packet_len++) {
                SCOPED_TRACE(::testing::Message() << "read=" << read << " len=" << len
                                                  << " packet_len=" << packet_len);
                CumBuffer buffer;
                ASSERT_EQ(buffer.Init(capacity), cumbuffer::OP_RSLT_OK);
                std::vector<char> skipped(capacity, '-');
                std::vector<char> data(capacity);
                for (size_t i = 0; i < capacity; i++) {
                    data[i] = (char)('a' + i);
                }
                if (read > 0) {
                    ASSERT_EQ(buffer.Append(read, skipped.data()), cumbuffer::OP_RSLT_OK);
                }
                // The unread data must not become empty : otherwise it could not wrap around.
                const size_t first_len = std::min(len, capacity - read);
                ASSERT_EQ(buffer.Append(first_len, data.data()), cumbuffer::OP_RSLT_OK);
                if (read > 0) {
                    ASSERT_EQ(buffer.ConsumeData(read), cumbuffer::OP_RSLT_OK);
                }
                ASSERT_EQ(buffer.Append(len - first_len, data.data() + first_len),
                          cumbuffer::OP_RSLT_OK);
                const bool is_divided = first_len > 0 && first_len < len;
                const uint64_t read_pos = buffer.GetCurReadPos();

                buffer.MoveToFront(packet_len);
                ExpectBufferEquals(buffer, std::deque<char>(data.begin(), data.begin() + len));
                if (is_divided || packet_len <= capacity - read) {
                    EXPECT_EQ(buffer.GetCurReadPos(), read_pos); // not moved
                }
                if (len > 0 && !is_divided) {
                    // The whole packet fits behind the read position.
                    if (packet_len > len) {
                        ASSERT_GE(buffer.GetLinearFreeSpace(), packet_len - len);
                        memcpy(buffer.GetLinearAppendPtr(), data.data() + len, packet_len - len);
                        buffer.IncreaseData(packet_len - len);
                    }
                    ASSERT_NE(buffer.GetContiguousData(packet_len), nullptr);
                    EXPECT_EQ(memcmp(buffer.GetContiguousData(packet_len), data.data(),
                                     packet_len), 0);
                }
            }
        }
    }
}
